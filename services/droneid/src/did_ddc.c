// SPDX-License-Identifier: MIT
/* Stage 1b: Anti-aliased baseband DDC + 10 MHz channel LPF + Lanczos-3 resampler
 * to exact 15.36 Msps + 2048-pt Welch PSD BW/CFO refinement (droneid.h).
 *
 * Supports arbitrary capture rates (full float half-band cascade — no CIC-2, preserving
 * flat passband across the full ±5 MHz OcuSync OFDM bandwidth):
 *   - 160 Msps -> 3 NEON half-band stages (/8: first, wide, sharp) -> 20.0 Msps -> folded 41-tap LPF -> Lanczos-3 -> 15.36 Msps
 *   -  80 Msps -> 2 NEON half-band stages (/4: wide, sharp)        -> 20.0 Msps -> folded 41-tap LPF -> Lanczos-3 -> 15.36 Msps
 *   -  40 Msps -> 1 NEON half-band stage  (/2: sharp)              -> 20.0 Msps -> folded 41-tap LPF -> Lanczos-3 -> 15.36 Msps
 *   -  25 / 30.72 / 15.36 Msps (replay): direct baseband shift     -> 10 MHz LPF -> Lanczos-3 -> 15.36 Msps
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "ddc_taps.h"
#include "droneid.h"

#define STAGES_MAX 3			/* up to /8 (160 -> 20 Msps) */
#define SIDE_MAX DDC_HB_SHARP_SIDE
#define LEAD_SAMPLES 512
#define LPF_TAPS 41
#define LPF_HALF (LPF_TAPS / 2)
#define LANCZOS_A 3			/* 6-tap Lanczos-3 anti-aliased resampler */
#define LANCZOS_PHASES 256
#define LANCZOS_TAPS (2 * LANCZOS_A)
#define WELCH_N 2048
#define WELCH_LOG2 11
#define WAIT_US 50000
#define WAIT_STEP_US 100

struct stage {
	const float *side;
	int n_side, taps;
	float *ev_re, *ev_im, *od_re, *od_im;
};

struct did_ddc {
	const struct did_ring_view *v;
	double fs, lo_hz, mid_fs;
	int n_stages, decim, delay;
	struct stage st[STAGES_MAX];
	float nco_re[DID_SLICE_SAMPLES + 8];
	float nco_im[DID_SLICE_SAMPLES + 8];
	float *mid_re, *mid_im;
	float *filt_re, *filt_im;
	int mid_cap;
	float lpf[LPF_TAPS];
	int use_lpf;

	uint16_t welch_bitrev[WELCH_N];
	float welch_tw_re[WELCH_N], welch_tw_im[WELCH_N];
	float welch_win[WELCH_N];
	float welch_psd[WELCH_N];
	float welch_sm[WELCH_N];
	float welch_re[WELCH_N], welch_im[WELCH_N];
	float lanczos_bank[LANCZOS_PHASES][LANCZOS_TAPS];
	_Atomic int lapped;
	_Atomic int64_t converted;
};

static void build_lpf(float taps[LPF_TAPS], double cutoff_hz, double fs)
{
	double fc = cutoff_hz / fs;
	double sum = 0.0;

	if (fc > 0.45)
		fc = 0.45;
	for (int k = 0; k < LPF_TAPS; k++) {
		double x = (double)(k - LPF_HALF);
		double u = (double)k / (double)(LPF_TAPS - 1);
		double win = 0.35875 - 0.48829 * cos(6.283185307179586 * u) +
			     0.14128 * cos(12.566370614359172 * u) -
			     0.01168 * cos(18.84955592153876 * u);
		double sinc = fabs(x) < 1e-9 ? 2.0 * fc
					     : sin(6.283185307179586 * fc * x) / (3.141592653589793 * x);
		double t = sinc * win;

		taps[k] = (float)t;
		sum += t;
	}
	if (fabs(sum) > 1e-9) {
		for (int k = 0; k < LPF_TAPS; k++)
			taps[k] = (float)(taps[k] / sum);
	}
}

void did_ddc_free(struct did_ddc *d)
{
	if (!d)
		return;
	for (int i = 0; i < STAGES_MAX; i++) {
		free(d->st[i].ev_re);
		free(d->st[i].ev_im);
		free(d->st[i].od_re);
		free(d->st[i].od_im);
	}
	free(d->mid_re);
	free(d->mid_im);
	free(d->filt_re);
	free(d->filt_im);
	free(d);
}

struct did_ddc *did_ddc_new(const struct did_ring_view *v, double fs, double lo_hz)
{
	struct did_ddc *d = calloc(1, sizeof(*d));
	int ok = 1, scale = 1;

	if (!d || fs < DID_BASEBAND_FS - 1e3) {
		free(d);
		return NULL;
	}
	d->v = v;
	d->fs = fs;
	d->lo_hz = lo_hz;

	/* Choose half-band decimation so mid_fs >= 15.36 Msps (20 Msps for 40/80/160). */
	d->decim = 1;
	d->n_stages = 0;
	while (d->n_stages < STAGES_MAX && (fs / (double)(d->decim * 2)) >= 19.0e6) {
		d->decim *= 2;
		d->n_stages++;
	}
	d->mid_fs = fs / (double)d->decim;

	for (int i = 0; i < d->n_stages; i++) {
		struct stage *s = &d->st[i];
		int from_last = d->n_stages - 1 - i;
		size_t room = (size_t)(2 * SIDE_MAX + DID_SLICE_SAMPLES / 2 + 8) * sizeof(float);

		s->side = from_last == 0 ? ddc_hb_sharp : from_last == 1 ? ddc_hb_wide : ddc_hb_first;
		s->n_side = from_last == 0 ? DDC_HB_SHARP_SIDE : from_last == 1 ? DDC_HB_WIDE_SIDE : DDC_HB_FIRST_SIDE;
		s->taps = 4 * s->n_side - 1;
		s->ev_re = malloc(room);
		s->ev_im = malloc(room);
		s->od_re = malloc(room);
		s->od_im = malloc(room);
		ok &= s->ev_re && s->ev_im && s->od_re && s->od_im;
		d->delay += scale * (s->taps - 1) / 2;
		scale *= 2;
	}

	d->mid_cap = 65536;
	d->mid_re = malloc((size_t)d->mid_cap * sizeof(float));
	d->mid_im = malloc((size_t)d->mid_cap * sizeof(float));
	d->filt_re = malloc((size_t)d->mid_cap * sizeof(float));
	d->filt_im = malloc((size_t)d->mid_cap * sizeof(float));
	if (!ok || !d->mid_re || !d->mid_im || !d->filt_re || !d->filt_im) {
		did_ddc_free(d);
		return NULL;
	}

	/* 10 MHz (±5.2 MHz) channel LPF whenever mid_fs exceeds 16 Msps. */
	d->use_lpf = d->mid_fs > 16.0e6;
	if (d->use_lpf)
		build_lpf(d->lpf, 5200000.0, d->mid_fs);

	/* Precompute 2048-pt Welch FFT tables and Hann window. */
	for (int i = 0; i < WELCH_N; i++) {
		int r = 0;

		for (int b = 0; b < WELCH_LOG2; b++)
			r = (r << 1) | ((i >> b) & 1);
		d->welch_bitrev[i] = (uint16_t)r;
		d->welch_win[i] = 0.5f * (1.0f - cosf(6.2831853f * (float)i / (float)(WELCH_N - 1)));
	}
	for (int len = 8; len <= WELCH_N; len <<= 1) {
		int half = len >> 1;

		for (int j = 0; j < half; j++) {
			double a = -6.28318530717958647692 * (double)j / (double)len;

			d->welch_tw_re[half + j] = (float)cos(a);
			d->welch_tw_im[half + j] = (float)sin(a);
		}
	}

	/* Precompute 256-phase normalized Lanczos-3 filter bank (zero sin() in per-sample loop). */
	for (int p = 0; p < LANCZOS_PHASES; p++) {
		double frac = (double)p / (double)LANCZOS_PHASES;
		double wsum = 0.0;
		double tmp[LANCZOS_TAPS];

		for (int k = 0; k < LANCZOS_TAPS; k++) {
			double x = frac - (double)(k - LANCZOS_A + 1);
			double lw;

			if (fabs(x) < 1e-9)
				lw = 1.0;
			else if (fabs(x) >= (double)LANCZOS_A)
				lw = 0.0;
			else {
				double px = M_PI * x;

				lw = (sin(px) / px) * (sin(px / (double)LANCZOS_A) / (px / (double)LANCZOS_A));
			}
			tmp[k] = lw;
			wsum += lw;
		}
		double inv = fabs(wsum) > 1e-9 ? (1.0 / wsum) : 1.0;

		for (int k = 0; k < LANCZOS_TAPS; k++)
			d->lanczos_bank[p][k] = (float)(tmp[k] * inv);
	}
	return d;
}

static void reset_stages(struct did_ddc *d)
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

/* Fill nco_re/nco_im[0..n-1] for an arbitrary frequency offset using 4-lane phasor stepping. */
static void fill_nco_chunk(float *restrict cre, float *restrict cim, int n,
			   double w, double *p_nc, double *p_ns, double dc_step, double ds_step)
{
	double nc = *p_nc, ns = *p_ns;
	int i = 0;

#if defined(__ARM_NEON)
	if (n >= 8) {
		double c4 = cos(4.0 * w), s4 = sin(4.0 * w);
		float32x4_t v_c4 = vdupq_n_f32((float)c4);
		float32x4_t v_s4 = vdupq_n_f32((float)s4);
		float a_c[4], a_s[4];

		for (int k = 0; k < 4; k++) {
			a_c[k] = (float)nc;
			a_s[k] = (float)ns;
			double tc = nc * dc_step - ns * ds_step;
			double ts = ns * dc_step + nc * ds_step;

			nc = tc;
			ns = ts;
		}
		float32x4_t vc = vld1q_f32(a_c);
		float32x4_t vs = vld1q_f32(a_s);

		for (; i + 4 <= n; i += 4) {
			vst1q_f32(cre + i, vc);
			vst1q_f32(cim + i, vs);
			if (((i + 4) & 63) == 0 && i + 4 < n) {
				/* Advance exact double phasor by 60 samples (already at i+4 from start)
				 * or resync directly from last double state every 64 samples. */
				float lc = vgetq_lane_f32(vc, 3), ls = vgetq_lane_f32(vs, 3);
				double inv = 1.0 / sqrt((double)lc * lc + (double)ls * ls);

				nc = (double)lc * inv;
				ns = (double)ls * inv;
				for (int k = 0; k < 4; k++) {
					double tc = nc * dc_step - ns * ds_step;
					double ts = ns * dc_step + nc * ds_step;

					nc = tc;
					ns = ts;
					a_c[k] = (float)nc;
					a_s[k] = (float)ns;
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
		/* Reconstruct exact double state at sample `i` from last emitted sample `i-1`. */
		double lc = (double)cre[i - 1], ls = (double)cim[i - 1];
		double inv = 1.0 / sqrt(lc * lc + ls * ls);

		lc *= inv;
		ls *= inv;
		nc = lc * dc_step - ls * ds_step;
		ns = ls * dc_step + lc * ds_step;
	}
#endif
	(void)w;
	for (; i < n; i++) {
		cre[i] = (float)nc;
		cim[i] = (float)ns;
		double tc = nc * dc_step - ns * ds_step;
		double ts = ns * dc_step + nc * ds_step;

		if ((i & 255) == 255) {
			double inv = 1.0 / sqrt(tc * tc + ts * ts);

			tc *= inv;
			ts *= inv;
		}
		nc = tc;
		ns = ts;
	}
	*p_nc = nc;
	*p_ns = ns;
}

/* Fused unpack + DC subtract + NCO mix into linear arrays (for n_stages == 0). */
static void mix_linear(const uint32_t *restrict x, const float *restrict c, const float *restrict sn,
		       int n, float dc_i, float dc_q, float *restrict ore, float *restrict oim)
{
	int i = 0;

#if defined(__ARM_NEON)
	const float32x4_t v_dci = vdupq_n_f32(dc_i);
	const float32x4_t v_dcq = vdupq_n_f32(dc_q);

	for (; i + 8 <= n; i += 8) {
		int16x8x2_t raw = vld2q_s16((const int16_t *)(const void *)(x + i));
		int16x8_t q16 = vshrq_n_s16(vshlq_n_s16(raw.val[0], 2), 2);
		int16x8_t i16 = vshrq_n_s16(vshlq_n_s16(raw.val[1], 2), 2);
		float32x4_t vi0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(i16))), v_dci);
		float32x4_t vi1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(i16))), v_dci);
		float32x4_t vq0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(q16))), v_dcq);
		float32x4_t vq1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(q16))), v_dcq);
		float32x4_t c0 = vld1q_f32(c + i), s0 = vld1q_f32(sn + i);
		float32x4_t c1 = vld1q_f32(c + i + 4), s1 = vld1q_f32(sn + i + 4);

		vst1q_f32(ore + i, vfmsq_f32(vmulq_f32(vi0, c0), vq0, s0));
		vst1q_f32(oim + i, vfmaq_f32(vmulq_f32(vi0, s0), vq0, c0));
		vst1q_f32(ore + i + 4, vfmsq_f32(vmulq_f32(vi1, c1), vq1, s1));
		vst1q_f32(oim + i + 4, vfmaq_f32(vmulq_f32(vi1, s1), vq1, c1));
	}
#endif
	for (; i < n; i++) {
		uint32_t w = x[i];
		float vi = (float)((int32_t)(w << 2) >> 18) - dc_i;
		float vq = (float)((int32_t)(w << 18) >> 18) - dc_q;

		ore[i] = vi * c[i] - vq * sn[i];
		oim[i] = vi * sn[i] + vq * c[i];
	}
}

/* Fused unpack + DC subtract + NCO mix + even/odd split directly into stage 0's arrays. */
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

static void halve(struct stage *s, int m, float *restrict out_re, float *restrict out_im)
{
	int n = s->n_side;

	switch (n) {
	case DDC_HB_FIRST_SIDE:
		halfband_ri(s->ev_re, s->od_re, s->ev_im, s->od_im, out_re, out_im, m, s->side, DDC_HB_FIRST_SIDE);
		break;
	case DDC_HB_WIDE_SIDE:
		halfband_ri(s->ev_re, s->od_re, s->ev_im, s->od_im, out_re, out_im, m, s->side, DDC_HB_WIDE_SIDE);
		break;
	default:
		halfband_ri(s->ev_re, s->od_re, s->ev_im, s->od_im, out_re, out_im, m, s->side, DDC_HB_SHARP_SIDE);
		break;
	}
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

	switch (n) {
	case DDC_HB_FIRST_SIDE:
		halfband_pairs_ri(s->ev_re, s->od_re, s->ev_im, s->od_im,
				  nev_re, nod_re, nev_im, nod_im, m, s->side, DDC_HB_FIRST_SIDE);
		break;
	case DDC_HB_WIDE_SIDE:
		halfband_pairs_ri(s->ev_re, s->od_re, s->ev_im, s->od_im,
				  nev_re, nod_re, nev_im, nod_im, m, s->side, DDC_HB_WIDE_SIDE);
		break;
	default:
		halfband_pairs_ri(s->ev_re, s->od_re, s->ev_im, s->od_im,
				  nev_re, nod_re, nev_im, nod_im, m, s->side, DDC_HB_SHARP_SIDE);
		break;
	}
	memmove(s->ev_re, s->ev_re + m, (size_t)(2 * n - 1) * sizeof(float));
	memmove(s->ev_im, s->ev_im + m, (size_t)(2 * n - 1) * sizeof(float));
	memmove(s->od_re, s->od_re + m, (size_t)n * sizeof(float));
	memmove(s->od_im, s->od_im + m, (size_t)n * sizeof(float));
}

/* Folded symmetric 41-tap FIR (halves multiplies via lpf[k] == lpf[40-k]) with 4-acc NEON. */
static void apply_lpf_sym(const float *restrict in_re, const float *restrict in_im,
			  float *restrict out_re, float *restrict out_im, int out_n,
			  const float h[LPF_TAPS])
{
	const float h_mid = h[LPF_HALF];
	int i = 0;

#if defined(__ARM_NEON)
	const float32x4_t v_mid = vdupq_n_f32(h_mid);

	for (; i + 8 <= out_n; i += 8) {
		float32x4_t r0 = vmulq_f32(v_mid, vld1q_f32(in_re + i + LPF_HALF));
		float32x4_t r1 = vmulq_f32(v_mid, vld1q_f32(in_re + i + 4 + LPF_HALF));
		float32x4_t m0 = vmulq_f32(v_mid, vld1q_f32(in_im + i + LPF_HALF));
		float32x4_t m1 = vmulq_f32(v_mid, vld1q_f32(in_im + i + 4 + LPF_HALF));

		for (int k = 0; k < LPF_HALF; k++) {
			float32x4_t vh = vdupq_n_f32(h[k]);
			int rk = LPF_TAPS - 1 - k;

			r0 = vfmaq_f32(r0, vaddq_f32(vld1q_f32(in_re + i + k), vld1q_f32(in_re + i + rk)), vh);
			r1 = vfmaq_f32(r1, vaddq_f32(vld1q_f32(in_re + i + 4 + k), vld1q_f32(in_re + i + 4 + rk)), vh);
			m0 = vfmaq_f32(m0, vaddq_f32(vld1q_f32(in_im + i + k), vld1q_f32(in_im + i + rk)), vh);
			m1 = vfmaq_f32(m1, vaddq_f32(vld1q_f32(in_im + i + 4 + k), vld1q_f32(in_im + i + 4 + rk)), vh);
		}
		vst1q_f32(out_re + i, r0);
		vst1q_f32(out_re + i + 4, r1);
		vst1q_f32(out_im + i, m0);
		vst1q_f32(out_im + i + 4, m1);
	}
#endif
	for (; i < out_n; i++) {
		float are = h_mid * in_re[i + LPF_HALF];
		float aim = h_mid * in_im[i + LPF_HALF];

		for (int k = 0; k < LPF_HALF; k++) {
			float hk = h[k];
			int rk = LPF_TAPS - 1 - k;

			are += hk * (in_re[i + k] + in_re[i + rk]);
			aim += hk * (in_im[i + k] + in_im[i + rk]);
		}
		out_re[i] = are;
		out_im[i] = aim;
	}
}

/* Split-rail radix-4/2 DIT NEON 2048-pt FFT for Welch PSD. */
static void welch_fft(const struct did_ddc *d, float *restrict re, float *restrict im)
{
#if defined(__ARM_NEON)
	for (int i = 0; i < WELCH_N; i += 16) {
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
		const float32x4_t wr = vld1q_f32(d->welch_tw_re + 4);
		const float32x4_t wi = vld1q_f32(d->welch_tw_im + 4);

		for (int i = 0; i < WELCH_N; i += 8) {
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
	for (int len = 16; len <= WELCH_N; len <<= 1) {
		const int half = len >> 1;
		const float *restrict wr_tab = d->welch_tw_re + half;
		const float *restrict wi_tab = d->welch_tw_im + half;

		for (int i = 0; i < WELCH_N; i += len) {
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
	for (int i = 0; i < WELCH_N; i += 4) {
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
	for (int len = 8; len <= WELCH_N; len <<= 1) {
		const int half = len >> 1;
		const float *restrict wr_tab = d->welch_tw_re + half;
		const float *restrict wi_tab = d->welch_tw_im + half;

		for (int i = 0; i < WELCH_N; i += len) {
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

/* 2048-pt Welch PSD over the 15.36 Msps burst -> measures occupied BW and coarse spectral center CFO. */
static void welch_psd_measure(struct did_ddc *d, const cf *iq, int n, double *cfo_hz, double *bw_hz)
{
	float *psd = d->welch_psd;
	float *sm = d->welch_sm;
	float *re = d->welch_re, *im = d->welch_im;
	const int half = WELCH_N / 2;
	int segs = 0;

	memset(psd, 0, sizeof(d->welch_psd));
	for (int start = 0; start + WELCH_N <= n; start += WELCH_N / 2) {
		const cf *src = iq + start;

		for (int i = 0; i < WELCH_N; i++) {
			float w = d->welch_win[i];
			int dst = d->welch_bitrev[i];

			re[dst] = crealf(src[i]) * w;
			im[dst] = cimagf(src[i]) * w;
		}
		welch_fft(d, re, im);
#if defined(__ARM_NEON)
		for (int b = 0; b < half; b += 4) {
			float32x4_t r0 = vld1q_f32(re + b + half), i0 = vld1q_f32(im + b + half);
			float32x4_t r1 = vld1q_f32(re + b), i1 = vld1q_f32(im + b);

			vst1q_f32(psd + b, vaddq_f32(vld1q_f32(psd + b),
						     vfmaq_f32(vmulq_f32(r0, r0), i0, i0)));
			vst1q_f32(psd + b + half, vaddq_f32(vld1q_f32(psd + b + half),
							    vfmaq_f32(vmulq_f32(r1, r1), i1, i1)));
		}
#else
		for (int b = 0; b < half; b++) {
			float r0 = re[b + half], i0 = im[b + half];
			float r1 = re[b], i1 = im[b];

			psd[b] += r0 * r0 + i0 * i0;
			psd[b + half] += r1 * r1 + i1 * i1;
		}
#endif
		segs++;
	}
	if (!segs) {
		*cfo_hz = 0.0;
		*bw_hz = 9.0e6;
		return;
	}
	/* Smooth PSD across 9 bins (~67 kHz) to locate band edges robustly (ignores DC notch). */
	float peak = 0.0f;

	for (int b = 0; b < WELCH_N; b++) {
		float s = 0.0f;
		int c = 0;

		for (int j = -4; j <= 4; j++) {
			int k = b + j;

			if (k >= 0 && k < WELCH_N) {
				s += psd[k];
				c++;
			}
		}
		sm[b] = s / (float)c;
		if (sm[b] > peak)
			peak = sm[b];
	}
	float thr = peak * 0.12f;	/* ~-9 dB band-edge threshold */
	int lo = WELCH_N / 2, hi = WELCH_N / 2;

	for (int b = 16; b < WELCH_N - 16; b++) {
		if (sm[b] >= thr) {
			lo = b;
			break;
		}
	}
	for (int b = WELCH_N - 17; b >= 16; b--) {
		if (sm[b] >= thr) {
			hi = b;
			break;
		}
	}
	double bin_hz = DID_BASEBAND_FS / (double)WELCH_N;

	*bw_hz = (double)(hi - lo + 1) * bin_hz;
	*cfo_hz = (0.5 * (double)(lo + hi) - (double)(WELCH_N / 2)) * bin_hz;
}

static void apply_shift(cf *iq, int n, double df_hz)
{
	if (fabs(df_hz) < 100.0)
		return;
	double w = -2.0 * M_PI * df_hz / DID_BASEBAND_FS;
	double c = 1.0, s = 0.0, dc = cos(w), ds = sin(w);
	int i = 0;

#if defined(__ARM_NEON)
	if (n >= 8) {
		float *iqf = (float *)(void *)iq;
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
			float32x4x2_t v = vld2q_f32(iqf + 2 * i);
			float32x4x2_t o = { .val = {
				vfmsq_f32(vmulq_f32(v.val[0], vc), v.val[1], vs),
				vfmaq_f32(vmulq_f32(v.val[0], vs), v.val[1], vc),
			} };

			vst2q_f32(iqf + 2 * i, o);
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
		float vi = crealf(iq[i]), vq = cimagf(iq[i]);

		iq[i] = (float)(vi * c - vq * s) + I * (float)(vi * s + vq * c);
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

int did_ddc_lapped(const struct did_ddc *d)
{
	return d ? atomic_load_explicit(&d->lapped, memory_order_relaxed) : 0;
}

int64_t did_ddc_converted(const struct did_ddc *d)
{
	return atomic_load_explicit(&d->converted, memory_order_relaxed);
}

int did_ddc_extract(struct did_ddc *d, double center_hz, int64_t first, int64_t last,
		    float dc_i, float dc_q, cf *out, int max_out, int64_t *out_start_sample,
		    double *coarse_cfo_hz, double *measured_bw_hz)
{
	if (!d || !out || max_out <= 0 || last <= first)
		return 0;

	atomic_store_explicit(&d->lapped, 0, memory_order_relaxed);

	/* Cap span to 2.0 ms to keep worker work strictly bounded. */
	int64_t max_span = (int64_t)llround(0.002 * d->fs);

	if (last - first > max_span)
		last = first + max_span;

	reset_stages(d);
	int64_t in_first = first > LEAD_SAMPLES ? first - LEAD_SAMPLES : 0;

	in_first -= in_first % d->decim;
	int64_t in_pos = in_first;
	int64_t in_last = last + d->delay + (int64_t)((LPF_TAPS + 16) * d->decim);

	in_last += (d->decim - (in_last % d->decim)) % d->decim;

	int64_t need_mid = (in_last - in_first) / d->decim + 64;

	if (need_mid > d->mid_cap) {
		float *nre = realloc(d->mid_re, (size_t)need_mid * sizeof(float));
		float *nim = realloc(d->mid_im, (size_t)need_mid * sizeof(float));
		float *fre = realloc(d->filt_re, (size_t)need_mid * sizeof(float));
		float *fim = realloc(d->filt_im, (size_t)need_mid * sizeof(float));

		if (!nre || !nim || !fre || !fim) {
			if (nre) d->mid_re = nre;
			if (nim) d->mid_im = nim;
			if (fre) d->filt_re = fre;
			if (fim) d->filt_im = fim;
			return 0;
		}
		d->mid_re = nre;
		d->mid_im = nim;
		d->filt_re = fre;
		d->filt_im = fim;
		d->mid_cap = (int)need_mid;
	}

	/* Incremental NCO for exact arbitrary frequency shift (center_hz - lo_hz). */
	double f_off = center_hz - d->lo_hz;
	double w = -2.0 * M_PI * f_off / d->fs;
	double phase0 = fmod(w * (double)in_first, 2.0 * M_PI);
	double nc = cos(phase0), ns = sin(phase0);
	double dc_step = cos(w), ds_step = sin(w);
	int mid_n = 0;
	int lapped = 0;

	while (in_pos < in_last) {
		uint64_t seq = (uint64_t)(in_pos / DID_SLICE_SAMPLES);
		int at = (int)(in_pos % DID_SLICE_SAMPLES);
		int n = DID_SLICE_SAMPLES - at;
		const uint32_t *words = did_ring_slice(d->v, seq);

		for (int waited = 0; !words && !d->v->final && seq >= did_ring_completed(d->v) && waited < WAIT_US;
		     waited += WAIT_STEP_US) {
			const struct timespec nap = { 0, WAIT_STEP_US * 1000L };

			nanosleep(&nap, NULL);
			words = did_ring_slice(d->v, seq);
		}
		if (!words) {
			lapped = seq < did_ring_completed(d->v);
			break;
		}
		if (n > in_last - in_pos)
			n = (int)(in_last - in_pos);
		n -= n % d->decim;
		if (n <= 0)
			break;

		if (in_pos + n < in_last) {
			uint64_t nseq = (uint64_t)((in_pos + n) / DID_SLICE_SAMPLES);
			const uint8_t *nxt = d->v->slices + (nseq % d->v->n_slices) * (uint64_t)DID_SLICE_BYTES;

			__builtin_prefetch(nxt, 0, 1);
			__builtin_prefetch(nxt + 64, 0, 1);
		}

		fill_nco_chunk(d->nco_re, d->nco_im, n, w, &nc, &ns, dc_step, ds_step);

		if (d->n_stages == 0) {
			mix_linear(words + at, d->nco_re, d->nco_im, n, dc_i, dc_q,
				   d->mid_re + mid_n, d->mid_im + mid_n);
		} else {
			struct stage *s0 = &d->st[0];

			mix_to_pairs(words + at, d->nco_re, d->nco_im, n, dc_i, dc_q,
				     s0->ev_re + 2 * s0->n_side - 1, s0->od_re + s0->n_side,
				     s0->ev_im + 2 * s0->n_side - 1, s0->od_im + s0->n_side);
		}
		atomic_thread_fence(memory_order_acquire);
		if (!did_ring_slice(d->v, seq)) {
			lapped = 1;
			break;
		}
		in_pos += n;
		atomic_fetch_add_explicit(&d->converted, (int64_t)n, memory_order_relaxed);

		if (d->n_stages == 0) {
			mid_n += n;
		} else {
			int m = n / 2;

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
	}

	if (lapped) {
		atomic_store_explicit(&d->lapped, 1, memory_order_relaxed);
		return 0;
	}
	if (mid_n <= LPF_TAPS + 2 * LANCZOS_A)
		return 0;

	/* Apply folded symmetric 10 MHz Blackman-Harris anti-alias channel LPF before resampling. */
	const float *src_re = d->mid_re;
	const float *src_im = d->mid_im;
	int src_n = mid_n;
	int lpf_off = 0;

	if (d->use_lpf) {
		src_n = mid_n - LPF_TAPS + 1;
		apply_lpf_sym(d->mid_re, d->mid_im, d->filt_re, d->filt_im, src_n, d->lpf);
		src_re = d->filt_re;
		src_im = d->filt_im;
		lpf_off = LPF_HALF;
	}

	/* Compute start position in src corresponding to `first`. */
	double start_mid = ((double)(first - in_first + d->delay) / (double)d->decim) - (double)lpf_off;

	if (start_mid < (double)LANCZOS_A)
		start_mid = (double)LANCZOS_A;
	if (out_start_sample)
		*out_start_sample = in_first + (int64_t)llround((start_mid + (double)lpf_off) * (double)d->decim) - d->delay;

	int out_n = 0;

	if (fabs(d->mid_fs - DID_BASEBAND_FS) < 1.0) {
		int s0 = (int)llround(start_mid);

		for (int i = s0; i < src_n && out_n < max_out; i++)
			out[out_n++] = src_re[i] + I * src_im[i];
	} else {
		/* Precomputed 256-phase Lanczos-3 polyphase FIR from mid_fs -> exact 15.36 Msps. */
		double step = d->mid_fs / DID_BASEBAND_FS;
		double pos = start_mid;
		double limit = (double)(src_n - LANCZOS_A - 1);

		while (pos < limit && out_n < max_out) {
			int base = (int)floor(pos);
			double frac = pos - (double)base;
			int ph = (int)(frac * (double)LANCZOS_PHASES + 0.5);

			if (ph >= LANCZOS_PHASES) {
				ph -= LANCZOS_PHASES;
				base++;
				if (base + LANCZOS_A >= src_n)
					break;
			}
			const float *restrict taps = d->lanczos_bank[ph];
			const float *restrict rp = src_re + base - LANCZOS_A + 1;
			const float *restrict ip = src_im + base - LANCZOS_A + 1;
			float are, aim;

#if defined(__ARM_NEON)
			float32x4_t vt = vld1q_f32(taps);
			float32x4_t vr = vmulq_f32(vt, vld1q_f32(rp));
			float32x4_t vi = vmulq_f32(vt, vld1q_f32(ip));

			are = vaddvq_f32(vr) + taps[4] * rp[4] + taps[5] * rp[5];
			aim = vaddvq_f32(vi) + taps[4] * ip[4] + taps[5] * ip[5];
#else
			are = taps[0] * rp[0] + taps[1] * rp[1] + taps[2] * rp[2] +
			      taps[3] * rp[3] + taps[4] * rp[4] + taps[5] * rp[5];
			aim = taps[0] * ip[0] + taps[1] * ip[1] + taps[2] * ip[2] +
			      taps[3] * ip[3] + taps[4] * ip[4] + taps[5] * ip[5];
#endif
			out[out_n++] = are + I * aim;
			pos += step;
		}
	}

	/* 2048-pt Welch PSD check + coarse CFO centering. */
	double ccfo = 0.0, mbw = 9.0e6;

	if (out_n >= WELCH_N) {
		welch_psd_measure(d, out, out_n, &ccfo, &mbw);
		if (fabs(ccfo) <= 1.5e6)
			apply_shift(out, out_n, ccfo);
		else
			ccfo = 0.0;
	}
	if (coarse_cfo_hz)
		*coarse_cfo_hz = ccfo;
	if (measured_bw_hz)
		*measured_bw_hz = mbw;
	return out_n;
}

void did_ddc_set_lo(struct did_ddc *d, double lo_hz)
{
	if (d)
		d->lo_hz = lo_hz;
}
