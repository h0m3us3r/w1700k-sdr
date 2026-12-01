// SPDX-License-Identifier: MIT
/* The down-converter (front.h): one Wi-Fi channel out of the wideband capture, as 20 Msps.
 *
 * The channel is mixed to 0 Hz with a cached per-channel NCO table (channel centres and the LO
 * differ by a multiple of a quarter megahertz, so the oscillator repeats within 640 samples),
 * then halved in rate once, twice or three times by half-band filters (ddc_taps.h).
 *
 * Optimizations (exact float32 equivalence to the 3-stage half-band definition):
 *   - Per-channel NCO cache: eliminates up to 640 sin/cos calls + 16 KB copy on every burst.
 *   - Fused unpack + DC subtract + NCO mix + even/odd de-interleave directly into stage 0's
 *     ev/od arrays (ARM64 NEON 8-sample/iter path + zero intermediate buffer copy).
 *   - Explicit ARM64 NEON 4-lane FMA halfband FIR fused with direct even/odd de-interleave
 *     into the next stage (zero intermediate buffer copy at 80 and 40 Msps too).
 *   - Ring-indexed output consumption in ddc_fill (zero memmove) + NEON vst2q_f32 interleave.
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "ddc_taps.h"
#include "front.h"

#define STAGES_MAX 3
#define NCO_MAX 640
#define SIDE_MAX DDC_HB_SHARP_SIDE
#define LEAD 256		/* samples of the capture read before the burst: the filters fill */
#define SETTLE 32		/* stream samples made and dropped after passing over some: what the
				 * filters remember of the past is 28 of them at the most */
#define CHUNK 512		/* capture samples converted at a time at least (and a slice at most) */
#define WAIT_US 50000		/* for a slice the radio has yet to write, before giving the frame up */
#define WAIT_STEP_US 100

struct nco_tab {
	int n;
	float re[NCO_MAX + SLICE_SAMPLES + 16];
	float im[NCO_MAX + SLICE_SAMPLES + 16];
};

/* One halving. Its input as pairs of samples, the first of a pair in `ev` and the second in
 * `od`, each rail apart; before the pairs that came in, what the filter still needs of the
 * past: 2 n_side - 1 samples of `ev` and n_side of `od`. */
struct stage {
	const float *side;
	int n_side, taps;
	float *ev_re, *ev_im, *od_re, *od_im;
};

struct ddc {
	const struct ring_view *v;
	double fs, lo_hz;
	int n_stages, decim, delay;
	struct stage st[STAGES_MAX];
	struct nco_tab *nco_cache[CHANNELS_MAX];
	const float *nco_re, *nco_im;
	int nco_n;				/* samples the oscillator repeats in */
	float dc_i, dc_q;
	int64_t in_first, in_pos, in_last;	/* capture samples: stream sample 0, the next to read, the end */
	int64_t out_pos;			/* stream samples made so far */
	int64_t converted;			/* capture samples read since ddc_start */
	float *out_re, *out_im;
	int out_at, out_have, lapped;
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

void ddc_free(struct ddc *d)
{
	if (!d)
		return;
	for (int i = 0; i < STAGES_MAX; i++) {
		free(d->st[i].ev_re);
		free(d->st[i].ev_im);
		free(d->st[i].od_re);
		free(d->st[i].od_im);
	}
	for (int ch = 0; ch < CHANNELS_MAX; ch++)
		free(d->nco_cache[ch]);
	free(d->out_re);
	free(d->out_im);
	free(d);
}

struct ddc *ddc_new(const struct ring_view *v, double fs, double lo_hz)
{
	struct ddc *d = calloc(1, sizeof(*d));
	int ok = 1, scale = 1;

	if (!d)
		return NULL;
	d->v = v;
	d->fs = fs;
	d->lo_hz = lo_hz;
	d->decim = (int)(fs / WIFI_FS + 0.5);
	d->n_stages = d->decim == 8 ? 3 : d->decim == 4 ? 2 : d->decim == 2 ? 1 : 0;
	if (!d->n_stages) {
		free(d);
		return NULL;
	}
	for (int i = 0; i < d->n_stages; i++) {
		struct stage *s = &d->st[i];
		/* from the last: the channel filter, the one for 80 to 40 Msps, the one for 160 to 80 */
		int from_last = d->n_stages - 1 - i;
		size_t room = (size_t)(2 * SIDE_MAX + SLICE_SAMPLES / 2 + 8) * sizeof(float);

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
	d->out_re = malloc(SLICE_SAMPLES * sizeof(float));
	d->out_im = malloc(SLICE_SAMPLES * sizeof(float));
	if (!ok || !d->out_re || !d->out_im) {
		ddc_free(d);
		return NULL;
	}
	return d;
}

static void reset(struct ddc *d)
{
	for (int i = 0; i < d->n_stages; i++) {
		struct stage *s = &d->st[i];
		size_t bytes = (size_t)(2 * s->n_side) * sizeof(float);

		memset(s->ev_re, 0, bytes);
		memset(s->ev_im, 0, bytes);
		memset(s->od_re, 0, bytes);
		memset(s->od_im, 0, bytes);
	}
	d->out_at = 0;
	d->out_have = 0;
}

static const struct nco_tab *get_nco(struct ddc *d, int channel)
{
	if (channel < 1 || channel >= CHANNELS_MAX)
		return NULL;
	struct nco_tab *t = d->nco_cache[channel];

	if (t)
		return t;
	t = malloc(sizeof(*t));
	if (!t)
		return NULL;
	int64_t hz = (int64_t)llround(wifi_channel_hz(channel) - d->lo_hz);
	int64_t rate = (int64_t)llround(d->fs);
	int64_t period = rate / gcd64(hz ? hz : rate, rate);

	t->n = period <= NCO_MAX ? (int)period : NCO_MAX;
	for (int n = 0; n < t->n; n++) {
		double a = -6.283185307179586 * (double)((hz * n) % rate) / (double)rate;

		t->re[n] = (float)cos(a);
		t->im[n] = (float)sin(a);
	}
	for (int n = t->n; n < t->n + SLICE_SAMPLES + 16; n++) {
		t->re[n] = t->re[n - t->n];
		t->im[n] = t->im[n - t->n];
	}
	d->nco_cache[channel] = t;
	return t;
}

void ddc_start(struct ddc *d, int channel, int64_t first, int64_t last, float dc_i, float dc_q)
{
	const struct nco_tab *t = get_nco(d, channel);

	if (t) {
		d->nco_re = t->re;
		d->nco_im = t->im;
		d->nco_n = t->n;
	}
	d->dc_i = dc_i;
	d->dc_q = dc_q;
	d->in_first = first > LEAD ? first - LEAD : 0;
	d->in_first -= d->in_first % d->decim;
	d->in_pos = d->in_first;
	d->in_last = last;
	d->out_pos = 0;
	d->converted = 0;
	d->lapped = 0;
	reset(d);
}

int64_t ddc_input_of(const struct ddc *d, int64_t n)
{
	return d->in_first + n * d->decim - d->delay;
}

int64_t ddc_stream_of(const struct ddc *d, int64_t input)
{
	int64_t n = (input - d->in_first + d->delay + d->decim - 1) / d->decim;

	return n > 0 ? n : 0;
}

int ddc_lapped(const struct ddc *d)
{
	return d->lapped;
}

int64_t ddc_converted(const struct ddc *d)
{
	return d->converted;
}

/* Fused unpack + DC subtract + complex NCO mix + even/odd split directly into stage 0's arrays.
 * `n` is an even number of input samples; writes n/2 samples to each of ev_re, od_re, ev_im, od_im. */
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

#if defined(__ARM_NEON)
/* Fused unpack + DC subtract + NCO mix + Stage 0 (DDC_HB_FIRST_SIDE=2) half-band filter
 * writing directly into Stage 1's ev/od buffers. Zero intermediate Stage 0 memory traffic.
 * Exploits exact NCO periodicity at 160 Msps:
 *   - nco_n == 1 (ch 7, 0 Hz offset): zero NCO loads & zero NCO multiplies
 *   - 16 % nco_n == 0 (ch 1, 3, 5, 9, 11, 13): hoisted constant NEON registers (zero NCO loads)
 *   - nco_n == 32 (ch 2, 4, 6, 8, 10, 12): hoisted NEON registers + 1-cycle sign flip (zero NCO loads)
 * `n` must be a multiple of 16; produces n/2 stage-0 outputs = n/4 pairs into dst_ev/dst_od. */
static void mix_and_halve0_neon(struct stage *s0, const uint32_t *restrict x,
				const float *restrict c, const float *restrict sn,
				int n, int nco_n, float dc_i, float dc_q,
				float *restrict dst_ev_re, float *restrict dst_od_re,
				float *restrict dst_ev_im, float *restrict dst_od_im)
{
	const float32x4_t v_dci = vdupq_n_f32(dc_i);
	const float32x4_t v_dcq = vdupq_n_f32(dc_q);
	const float32x4_t v_half = vdupq_n_f32(0.5f);
	const float32x4_t v_h0 = vdupq_n_f32(ddc_hb_first[0]);
	const float32x4_t v_h1 = vdupq_n_f32(ddc_hb_first[1]);
	float32x4_t pev_re = { 0.0f, s0->ev_re[0], s0->ev_re[1], s0->ev_re[2] };
	float32x4_t pod_re = { 0.0f, 0.0f, s0->od_re[0], s0->od_re[1] };
	float32x4_t pev_im = { 0.0f, s0->ev_im[0], s0->ev_im[1], s0->ev_im[2] };
	float32x4_t pod_im = { 0.0f, 0.0f, s0->od_im[0], s0->od_im[1] };

#define STAGE0_FIR(ER0, EI0, OR0, OI0, ER1, EI1, OR1, OI1) do { \
	float32x4_t yr0 = vmulq_f32(v_half, vextq_f32(pod_re, (OR0), 2)); \
	float32x4_t yi0 = vmulq_f32(v_half, vextq_f32(pod_im, (OI0), 2)); \
	float32x4_t yr1 = vmulq_f32(v_half, vextq_f32((OR0), (OR1), 2)); \
	float32x4_t yi1 = vmulq_f32(v_half, vextq_f32((OI0), (OI1), 2)); \
	yr0 = vfmaq_f32(yr0, vaddq_f32(vextq_f32(pev_re, (ER0), 2), vextq_f32(pev_re, (ER0), 3)), v_h0); \
	yi0 = vfmaq_f32(yi0, vaddq_f32(vextq_f32(pev_im, (EI0), 2), vextq_f32(pev_im, (EI0), 3)), v_h0); \
	yr1 = vfmaq_f32(yr1, vaddq_f32(vextq_f32((ER0), (ER1), 2), vextq_f32((ER0), (ER1), 3)), v_h0); \
	yi1 = vfmaq_f32(yi1, vaddq_f32(vextq_f32((EI0), (EI1), 2), vextq_f32((EI0), (EI1), 3)), v_h0); \
	yr0 = vfmaq_f32(yr0, vaddq_f32(vextq_f32(pev_re, (ER0), 1), (ER0)), v_h1); \
	yi0 = vfmaq_f32(yi0, vaddq_f32(vextq_f32(pev_im, (EI0), 1), (EI0)), v_h1); \
	yr1 = vfmaq_f32(yr1, vaddq_f32(vextq_f32((ER0), (ER1), 1), (ER1)), v_h1); \
	yi1 = vfmaq_f32(yi1, vaddq_f32(vextq_f32((EI0), (EI1), 1), (EI1)), v_h1); \
	pev_re = (ER1); pod_re = (OR1); pev_im = (EI1); pod_im = (OI1); \
	vst1q_f32(dst_ev_re + k, vuzp1q_f32(yr0, yr1)); \
	vst1q_f32(dst_od_re + k, vuzp2q_f32(yr0, yr1)); \
	vst1q_f32(dst_ev_im + k, vuzp1q_f32(yi0, yi1)); \
	vst1q_f32(dst_od_im + k, vuzp2q_f32(yi0, yi1)); \
} while (0)

	if (nco_n == 1) {
		/* Zero-offset channel (e.g. ch 7 at LO=2442 MHz): no NCO loads or multiplies. */
		for (int i = 0, k = 0; i < n; i += 16, k += 4) {
			__builtin_prefetch(x + i + 64, 0, 0);
			int16x8x4_t raw = vld4q_s16((const int16_t *)(const void *)(x + i));
			int16x8_t qe = vshrq_n_s16(vshlq_n_s16(raw.val[0], 2), 2);
			int16x8_t ie = vshrq_n_s16(vshlq_n_s16(raw.val[1], 2), 2);
			int16x8_t qo = vshrq_n_s16(vshlq_n_s16(raw.val[2], 2), 2);
			int16x8_t io = vshrq_n_s16(vshlq_n_s16(raw.val[3], 2), 2);
			float32x4_t er0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(ie))), v_dci);
			float32x4_t ei0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(qe))), v_dcq);
			float32x4_t or0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(io))), v_dci);
			float32x4_t oi0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(qo))), v_dcq);
			float32x4_t er1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(ie))), v_dci);
			float32x4_t ei1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(qe))), v_dcq);
			float32x4_t or1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(io))), v_dci);
			float32x4_t oi1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(qo))), v_dcq);

			STAGE0_FIR(er0, ei0, or0, oi0, er1, ei1, or1, oi1);
		}
	} else if (16 % nco_n == 0 || nco_n == 32) {
		/* All 160 Msps channels 1..13: NCO repeats every 8, 16, or 32 (half-wave antisymmetric). */
		const int flip = (nco_n == 32);
		float32x4x2_t nc0 = vld2q_f32(c), ns0 = vld2q_f32(sn);
		float32x4x2_t nc1 = vld2q_f32(c + 8), ns1 = vld2q_f32(sn + 8);

		for (int i = 0, k = 0; i < n; i += 16, k += 4) {
			__builtin_prefetch(x + i + 64, 0, 0);
			int16x8x4_t raw = vld4q_s16((const int16_t *)(const void *)(x + i));
			int16x8_t qe = vshrq_n_s16(vshlq_n_s16(raw.val[0], 2), 2);
			int16x8_t ie = vshrq_n_s16(vshlq_n_s16(raw.val[1], 2), 2);
			int16x8_t qo = vshrq_n_s16(vshlq_n_s16(raw.val[2], 2), 2);
			int16x8_t io = vshrq_n_s16(vshlq_n_s16(raw.val[3], 2), 2);

			float32x4_t vie0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(ie))), v_dci);
			float32x4_t vqe0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(qe))), v_dcq);
			float32x4_t vio0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(io))), v_dci);
			float32x4_t vqo0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(qo))), v_dcq);
			float32x4_t er0 = vfmsq_f32(vmulq_f32(vie0, nc0.val[0]), vqe0, ns0.val[0]);
			float32x4_t ei0 = vfmaq_f32(vmulq_f32(vie0, ns0.val[0]), vqe0, nc0.val[0]);
			float32x4_t or0 = vfmsq_f32(vmulq_f32(vio0, nc0.val[1]), vqo0, ns0.val[1]);
			float32x4_t oi0 = vfmaq_f32(vmulq_f32(vio0, ns0.val[1]), vqo0, nc0.val[1]);

			float32x4_t vie1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(ie))), v_dci);
			float32x4_t vqe1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(qe))), v_dcq);
			float32x4_t vio1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(io))), v_dci);
			float32x4_t vqo1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(qo))), v_dcq);
			float32x4_t er1 = vfmsq_f32(vmulq_f32(vie1, nc1.val[0]), vqe1, ns1.val[0]);
			float32x4_t ei1 = vfmaq_f32(vmulq_f32(vie1, ns1.val[0]), vqe1, nc1.val[0]);
			float32x4_t or1 = vfmsq_f32(vmulq_f32(vio1, nc1.val[1]), vqo1, ns1.val[1]);
			float32x4_t oi1 = vfmaq_f32(vmulq_f32(vio1, ns1.val[1]), vqo1, nc1.val[1]);

			STAGE0_FIR(er0, ei0, or0, oi0, er1, ei1, or1, oi1);
			if (flip) {
				nc0.val[0] = vnegq_f32(nc0.val[0]); nc0.val[1] = vnegq_f32(nc0.val[1]);
				ns0.val[0] = vnegq_f32(ns0.val[0]); ns0.val[1] = vnegq_f32(ns0.val[1]);
				nc1.val[0] = vnegq_f32(nc1.val[0]); nc1.val[1] = vnegq_f32(nc1.val[1]);
				ns1.val[0] = vnegq_f32(ns1.val[0]); ns1.val[1] = vnegq_f32(ns1.val[1]);
			}
		}
	} else {
		for (int i = 0, k = 0; i < n; i += 16, k += 4) {
			__builtin_prefetch(x + i + 64, 0, 0);
			int16x8x4_t raw = vld4q_s16((const int16_t *)(const void *)(x + i));
			int16x8_t qe = vshrq_n_s16(vshlq_n_s16(raw.val[0], 2), 2);
			int16x8_t ie = vshrq_n_s16(vshlq_n_s16(raw.val[1], 2), 2);
			int16x8_t qo = vshrq_n_s16(vshlq_n_s16(raw.val[2], 2), 2);
			int16x8_t io = vshrq_n_s16(vshlq_n_s16(raw.val[3], 2), 2);

			float32x4_t vie0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(ie))), v_dci);
			float32x4_t vqe0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(qe))), v_dcq);
			float32x4_t vio0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(io))), v_dci);
			float32x4_t vqo0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(qo))), v_dcq);
			float32x4x2_t nc0 = vld2q_f32(c + i);
			float32x4x2_t ns0 = vld2q_f32(sn + i);
			float32x4_t er0 = vfmsq_f32(vmulq_f32(vie0, nc0.val[0]), vqe0, ns0.val[0]);
			float32x4_t ei0 = vfmaq_f32(vmulq_f32(vie0, ns0.val[0]), vqe0, nc0.val[0]);
			float32x4_t or0 = vfmsq_f32(vmulq_f32(vio0, nc0.val[1]), vqo0, ns0.val[1]);
			float32x4_t oi0 = vfmaq_f32(vmulq_f32(vio0, ns0.val[1]), vqo0, nc0.val[1]);

			float32x4_t vie1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(ie))), v_dci);
			float32x4_t vqe1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(qe))), v_dcq);
			float32x4_t vio1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(io))), v_dci);
			float32x4_t vqo1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(qo))), v_dcq);
			float32x4x2_t nc1 = vld2q_f32(c + i + 8);
			float32x4x2_t ns1 = vld2q_f32(sn + i + 8);
			float32x4_t er1 = vfmsq_f32(vmulq_f32(vie1, nc1.val[0]), vqe1, ns1.val[0]);
			float32x4_t ei1 = vfmaq_f32(vmulq_f32(vie1, ns1.val[0]), vqe1, nc1.val[0]);
			float32x4_t or1 = vfmsq_f32(vmulq_f32(vio1, nc1.val[1]), vqo1, ns1.val[1]);
			float32x4_t oi1 = vfmaq_f32(vmulq_f32(vio1, ns1.val[1]), vqo1, nc1.val[1]);

			STAGE0_FIR(er0, ei0, or0, oi0, er1, ei1, or1, oi1);
		}
	}
#undef STAGE0_FIR
	s0->ev_re[0] = vgetq_lane_f32(pev_re, 1);
	s0->ev_re[1] = vgetq_lane_f32(pev_re, 2);
	s0->ev_re[2] = vgetq_lane_f32(pev_re, 3);
	s0->od_re[0] = vgetq_lane_f32(pod_re, 2);
	s0->od_re[1] = vgetq_lane_f32(pod_re, 3);
	s0->ev_im[0] = vgetq_lane_f32(pev_im, 1);
	s0->ev_im[1] = vgetq_lane_f32(pev_im, 2);
	s0->ev_im[2] = vgetq_lane_f32(pev_im, 3);
	s0->od_im[0] = vgetq_lane_f32(pod_im, 2);
	s0->od_im[1] = vgetq_lane_f32(pod_im, 3);
}
#endif

/* `m` outputs of a half-band filter with `n` taps a side into flat arrays `ore`, `oim`.
 * Interleaves real and imaginary rails with 4 independent accumulators on ARM64 NEON to hide
 * Cortex-A53's in-order FMA latency completely. */
static inline __attribute__((always_inline)) void halfband_ri(const float *restrict ev_re, const float *restrict od_re,
							      const float *restrict ev_im, const float *restrict od_im,
							      float *restrict ore, float *restrict oim,
							      int m, const float *h, int n)
{
	int i = 0;

#if defined(__ARM_NEON)
	const float32x4_t v_half = vdupq_n_f32(0.5f);

	if (n == DDC_HB_SHARP_SIDE && m >= 8) {
		const float32x4_t vh0 = vld1q_f32(h), vh1 = vld1q_f32(h + 4), vh2 = vld1q_f32(h + 8);
		float32x4_t er0 = vld1q_f32(ev_re),      er1 = vld1q_f32(ev_re + 4);
		float32x4_t er2 = vld1q_f32(ev_re + 8),  er3 = vld1q_f32(ev_re + 12);
		float32x4_t er4 = vld1q_f32(ev_re + 16), er5 = vld1q_f32(ev_re + 20);
		float32x4_t ei0 = vld1q_f32(ev_im),      ei1 = vld1q_f32(ev_im + 4);
		float32x4_t ei2 = vld1q_f32(ev_im + 8),  ei3 = vld1q_f32(ev_im + 12);
		float32x4_t ei4 = vld1q_f32(ev_im + 16), ei5 = vld1q_f32(ev_im + 20);

		for (; i + 8 <= m; i += 8) {
			float32x4_t er6 = vld1q_f32(ev_re + i + 24), er7 = vld1q_f32(ev_re + i + 28);
			float32x4_t ei6 = vld1q_f32(ev_im + i + 24), ei7 = vld1q_f32(ev_im + i + 28);
			float32x4_t r0 = vmulq_f32(v_half, vld1q_f32(od_re + i));
			float32x4_t r1 = vmulq_f32(v_half, vld1q_f32(od_re + i + 4));
			float32x4_t m0 = vmulq_f32(v_half, vld1q_f32(od_im + i));
			float32x4_t m1 = vmulq_f32(v_half, vld1q_f32(od_im + i + 4));

#define SHARP_TAP(A0, B0, A1, B1, IA0, IB0, IA1, IB1, VH, L) do { \
	r0 = vfmaq_laneq_f32(r0, vaddq_f32(A0, B0), VH, L); \
	r1 = vfmaq_laneq_f32(r1, vaddq_f32(A1, B1), VH, L); \
	m0 = vfmaq_laneq_f32(m0, vaddq_f32(IA0, IB0), VH, L); \
	m1 = vfmaq_laneq_f32(m1, vaddq_f32(IA1, IB1), VH, L); \
} while (0)
			SHARP_TAP(vextq_f32(er2, er3, 3), er3, vextq_f32(er3, er4, 3), er4,
				  vextq_f32(ei2, ei3, 3), ei3, vextq_f32(ei3, ei4, 3), ei4, vh0, 0);
			SHARP_TAP(vextq_f32(er2, er3, 2), vextq_f32(er3, er4, 1), vextq_f32(er3, er4, 2), vextq_f32(er4, er5, 1),
				  vextq_f32(ei2, ei3, 2), vextq_f32(ei3, ei4, 1), vextq_f32(ei3, ei4, 2), vextq_f32(ei4, ei5, 1), vh0, 1);
			SHARP_TAP(vextq_f32(er2, er3, 1), vextq_f32(er3, er4, 2), vextq_f32(er3, er4, 1), vextq_f32(er4, er5, 2),
				  vextq_f32(ei2, ei3, 1), vextq_f32(ei3, ei4, 2), vextq_f32(ei3, ei4, 1), vextq_f32(ei4, ei5, 2), vh0, 2);
			SHARP_TAP(er2, vextq_f32(er3, er4, 3), er3, vextq_f32(er4, er5, 3),
				  ei2, vextq_f32(ei3, ei4, 3), ei3, vextq_f32(ei4, ei5, 3), vh0, 3);

			SHARP_TAP(vextq_f32(er1, er2, 3), er4, vextq_f32(er2, er3, 3), er5,
				  vextq_f32(ei1, ei2, 3), ei4, vextq_f32(ei2, ei3, 3), ei5, vh1, 0);
			SHARP_TAP(vextq_f32(er1, er2, 2), vextq_f32(er4, er5, 1), vextq_f32(er2, er3, 2), vextq_f32(er5, er6, 1),
				  vextq_f32(ei1, ei2, 2), vextq_f32(ei4, ei5, 1), vextq_f32(ei2, ei3, 2), vextq_f32(ei5, ei6, 1), vh1, 1);
			SHARP_TAP(vextq_f32(er1, er2, 1), vextq_f32(er4, er5, 2), vextq_f32(er2, er3, 1), vextq_f32(er5, er6, 2),
				  vextq_f32(ei1, ei2, 1), vextq_f32(ei4, ei5, 2), vextq_f32(ei2, ei3, 1), vextq_f32(ei5, ei6, 2), vh1, 2);
			SHARP_TAP(er1, vextq_f32(er4, er5, 3), er2, vextq_f32(er5, er6, 3),
				  ei1, vextq_f32(ei4, ei5, 3), ei2, vextq_f32(ei5, ei6, 3), vh1, 3);

			SHARP_TAP(vextq_f32(er0, er1, 3), er5, vextq_f32(er1, er2, 3), er6,
				  vextq_f32(ei0, ei1, 3), ei5, vextq_f32(ei1, ei2, 3), ei6, vh2, 0);
			SHARP_TAP(vextq_f32(er0, er1, 2), vextq_f32(er5, er6, 1), vextq_f32(er1, er2, 2), vextq_f32(er6, er7, 1),
				  vextq_f32(ei0, ei1, 2), vextq_f32(ei5, ei6, 1), vextq_f32(ei1, ei2, 2), vextq_f32(ei6, ei7, 1), vh2, 1);
			SHARP_TAP(vextq_f32(er0, er1, 1), vextq_f32(er5, er6, 2), vextq_f32(er1, er2, 1), vextq_f32(er6, er7, 2),
				  vextq_f32(ei0, ei1, 1), vextq_f32(ei5, ei6, 2), vextq_f32(ei1, ei2, 1), vextq_f32(ei6, ei7, 2), vh2, 2);
			SHARP_TAP(er0, vextq_f32(er5, er6, 3), er1, vextq_f32(er6, er7, 3),
				  ei0, vextq_f32(ei5, ei6, 3), ei1, vextq_f32(ei6, ei7, 3), vh2, 3);
#undef SHARP_TAP
			er0 = er2; er1 = er3; er2 = er4; er3 = er5; er4 = er6; er5 = er7;
			ei0 = ei2; ei1 = ei3; ei2 = ei4; ei3 = ei5; ei4 = ei6; ei5 = ei7;
			vst1q_f32(ore + i, r0);
			vst1q_f32(ore + i + 4, r1);
			vst1q_f32(oim + i, m0);
			vst1q_f32(oim + i + 4, m1);
		}
	} else {
		for (; i + 8 <= m; i += 8) {
			float32x4_t r0 = vmulq_f32(v_half, vld1q_f32(od_re + i));
			float32x4_t r1 = vmulq_f32(v_half, vld1q_f32(od_re + i + 4));
			float32x4_t m0 = vmulq_f32(v_half, vld1q_f32(od_im + i));
			float32x4_t m1 = vmulq_f32(v_half, vld1q_f32(od_im + i + 4));

			for (int j = 0; j < n; j++) {
				float32x4_t vh = vdupq_n_f32(h[j]);
				float32x4_t sr0 = vaddq_f32(vld1q_f32(ev_re + i + n - 1 - j), vld1q_f32(ev_re + i + n + j));
				float32x4_t sr1 = vaddq_f32(vld1q_f32(ev_re + i + 4 + n - 1 - j),
							    vld1q_f32(ev_re + i + 4 + n + j));
				float32x4_t si0 = vaddq_f32(vld1q_f32(ev_im + i + n - 1 - j), vld1q_f32(ev_im + i + n + j));
				float32x4_t si1 = vaddq_f32(vld1q_f32(ev_im + i + 4 + n - 1 - j),
							    vld1q_f32(ev_im + i + 4 + n + j));

				r0 = vfmaq_f32(r0, sr0, vh);
				r1 = vfmaq_f32(r1, sr1, vh);
				m0 = vfmaq_f32(m0, si0, vh);
				m1 = vfmaq_f32(m1, si1, vh);
			}
			vst1q_f32(ore + i, r0);
			vst1q_f32(ore + i + 4, r1);
			vst1q_f32(oim + i, m0);
			vst1q_f32(oim + i + 4, m1);
		}
	}
	for (; i + 4 <= m; i += 4) {
		float32x4_t r0 = vmulq_f32(v_half, vld1q_f32(od_re + i));
		float32x4_t m0 = vmulq_f32(v_half, vld1q_f32(od_im + i));

		for (int j = 0; j < n; j++) {
			float32x4_t vh = vdupq_n_f32(h[j]);
			float32x4_t sr0 = vaddq_f32(vld1q_f32(ev_re + i + n - 1 - j), vld1q_f32(ev_re + i + n + j));
			float32x4_t si0 = vaddq_f32(vld1q_f32(ev_im + i + n - 1 - j), vld1q_f32(ev_im + i + n + j));

			r0 = vfmaq_f32(r0, sr0, vh);
			m0 = vfmaq_f32(m0, si0, vh);
		}
		vst1q_f32(ore + i, r0);
		vst1q_f32(oim + i, m0);
	}
#endif
	for (; i < m; i++) {
		float acc_r = 0.5f * od_re[i], acc_i = 0.5f * od_im[i];

		for (int j = 0; j < n; j++) {
			float hj = h[j];

			acc_r += hj * (ev_re[i + n - 1 - j] + ev_re[i + n + j]);
			acc_i += hj * (ev_im[i + n - 1 - j] + ev_im[i + n + j]);
		}
		ore[i] = acc_r;
		oim[i] = acc_i;
	}
}

/* `m` (even) outputs of a half-band filter split directly into dst_ev/dst_od for both rails. */
static inline __attribute__((always_inline)) void halfband_pairs_ri(
	const float *restrict ev_re, const float *restrict od_re,
	const float *restrict ev_im, const float *restrict od_im,
	float *restrict dst_ev_re, float *restrict dst_od_re,
	float *restrict dst_ev_im, float *restrict dst_od_im,
	int m, const float *h, int n)
{
	int i = 0, k = 0;

#if defined(__ARM_NEON)
	const float32x4_t v_half = vdupq_n_f32(0.5f);

	if (n == DDC_HB_WIDE_SIDE && m >= 8) {
		const float32x4_t h0 = vdupq_n_f32(h[0]), h1 = vdupq_n_f32(h[1]);
		const float32x4_t h2 = vdupq_n_f32(h[2]), h3 = vdupq_n_f32(h[3]);
		float32x4_t er0 = vld1q_f32(ev_re), er1 = vld1q_f32(ev_re + 4);
		float32x4_t ei0 = vld1q_f32(ev_im), ei1 = vld1q_f32(ev_im + 4);

		for (; i + 8 <= m; i += 8, k += 4) {
			float32x4_t er2 = vld1q_f32(ev_re + i + 8), er3 = vld1q_f32(ev_re + i + 12);
			float32x4_t ei2 = vld1q_f32(ev_im + i + 8), ei3 = vld1q_f32(ev_im + i + 12);
			float32x4_t r0 = vmulq_f32(v_half, vld1q_f32(od_re + i));
			float32x4_t r1 = vmulq_f32(v_half, vld1q_f32(od_re + i + 4));
			float32x4_t m0 = vmulq_f32(v_half, vld1q_f32(od_im + i));
			float32x4_t m1 = vmulq_f32(v_half, vld1q_f32(od_im + i + 4));

			r0 = vfmaq_f32(r0, vaddq_f32(vextq_f32(er0, er1, 3), er1), h0);
			r1 = vfmaq_f32(r1, vaddq_f32(vextq_f32(er1, er2, 3), er2), h0);
			m0 = vfmaq_f32(m0, vaddq_f32(vextq_f32(ei0, ei1, 3), ei1), h0);
			m1 = vfmaq_f32(m1, vaddq_f32(vextq_f32(ei1, ei2, 3), ei2), h0);

			r0 = vfmaq_f32(r0, vaddq_f32(vextq_f32(er0, er1, 2), vextq_f32(er1, er2, 1)), h1);
			r1 = vfmaq_f32(r1, vaddq_f32(vextq_f32(er1, er2, 2), vextq_f32(er2, er3, 1)), h1);
			m0 = vfmaq_f32(m0, vaddq_f32(vextq_f32(ei0, ei1, 2), vextq_f32(ei1, ei2, 1)), h1);
			m1 = vfmaq_f32(m1, vaddq_f32(vextq_f32(ei1, ei2, 2), vextq_f32(ei2, ei3, 1)), h1);

			r0 = vfmaq_f32(r0, vaddq_f32(vextq_f32(er0, er1, 1), vextq_f32(er1, er2, 2)), h2);
			r1 = vfmaq_f32(r1, vaddq_f32(vextq_f32(er1, er2, 1), vextq_f32(er2, er3, 2)), h2);
			m0 = vfmaq_f32(m0, vaddq_f32(vextq_f32(ei0, ei1, 1), vextq_f32(ei1, ei2, 2)), h2);
			m1 = vfmaq_f32(m1, vaddq_f32(vextq_f32(ei1, ei2, 1), vextq_f32(ei2, ei3, 2)), h2);

			r0 = vfmaq_f32(r0, vaddq_f32(er0, vextq_f32(er1, er2, 3)), h3);
			r1 = vfmaq_f32(r1, vaddq_f32(er1, vextq_f32(er2, er3, 3)), h3);
			m0 = vfmaq_f32(m0, vaddq_f32(ei0, vextq_f32(ei1, ei2, 3)), h3);
			m1 = vfmaq_f32(m1, vaddq_f32(ei1, vextq_f32(ei2, ei3, 3)), h3);

			er0 = er2; er1 = er3;
			ei0 = ei2; ei1 = ei3;
			vst1q_f32(dst_ev_re + k, vuzp1q_f32(r0, r1));
			vst1q_f32(dst_od_re + k, vuzp2q_f32(r0, r1));
			vst1q_f32(dst_ev_im + k, vuzp1q_f32(m0, m1));
			vst1q_f32(dst_od_im + k, vuzp2q_f32(m0, m1));
		}
	} else {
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

/* Halve the rate of the `m` pairs a stage was given, into `ore` and `oim`, and keep of them what
 * the next ones will need. */
static void halve(struct stage *s, int m, float *restrict ore, float *restrict oim)
{
	int n = s->n_side;

	switch (n) {
	case DDC_HB_FIRST_SIDE:
		halfband_ri(s->ev_re, s->od_re, s->ev_im, s->od_im, ore, oim, m, s->side, DDC_HB_FIRST_SIDE);
		break;
	case DDC_HB_WIDE_SIDE:
		halfband_ri(s->ev_re, s->od_re, s->ev_im, s->od_im, ore, oim, m, s->side, DDC_HB_WIDE_SIDE);
		break;
	default:
		halfband_ri(s->ev_re, s->od_re, s->ev_im, s->od_im, ore, oim, m, s->side, DDC_HB_SHARP_SIDE);
		break;
	}
	memmove(s->ev_re, s->ev_re + m, (size_t)(2 * n - 1) * sizeof(float));
	memmove(s->ev_im, s->ev_im + m, (size_t)(2 * n - 1) * sizeof(float));
	memmove(s->od_re, s->od_re + m, (size_t)n * sizeof(float));
	memmove(s->od_im, s->od_im + m, (size_t)n * sizeof(float));
}

/* Halve the rate of `m` (even) pairs directly into `next`'s ev/od input buffers at pair offset `off`. */
static void halve_to_next_at(struct stage *s, int m, struct stage *next, int off)
{
	int n = s->n_side;
	float *nev_re = next->ev_re + 2 * next->n_side - 1 + off;
	float *nod_re = next->od_re + next->n_side + off;
	float *nev_im = next->ev_im + 2 * next->n_side - 1 + off;
	float *nod_im = next->od_im + next->n_side + off;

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

/* Read as much of the capture as makes `want` samples of the stream (a slice's worth at most,
 * and not much less than was asked for: what the reader then passes over was not converted for
 * nothing) and push it through. 0 at the end. */
static int more(struct ddc *d, int want)
{
	struct stage *s0 = &d->st[0];
	uint64_t seq = (uint64_t)(d->in_pos / SLICE_SAMPLES);
	int at = (int)(d->in_pos % SLICE_SAMPLES), n = SLICE_SAMPLES - at, m;
	int64_t need = (int64_t)want * d->decim;
	const uint32_t *w;

	if (d->in_pos >= d->in_last)
		return 0;
	w = ring_slice(d->v, seq);
	/* Not written yet: a frame that outlasts its burst is being read to its end. The radio
	 * completes a slice every few microseconds; if it has stopped, so does this. */
	for (int waited = 0; !w && !d->v->final && seq >= ring_completed(d->v) && waited < WAIT_US; waited += WAIT_STEP_US) {
		const struct timespec nap = { 0, WAIT_STEP_US * 1000L };

		nanosleep(&nap, NULL);
		w = ring_slice(d->v, seq);
	}
	if (!w) {
		d->lapped = seq < ring_completed(d->v);
		return 0;
	}
	if (n > d->in_last - d->in_pos)
		n = (int)(d->in_last - d->in_pos);
	if (need < CHUNK)
		need = CHUNK;
	if (n > need)
		n = (int)need;
	/* A whole number of the stream's samples: every stage is then given whole pairs, and
	 * nothing is left over between calls. */
	n -= n % d->decim;
	if (n <= 0)
		return 0;
	w += at;
	{
		const int nco_off = (int)(d->in_pos % d->nco_n);
		int start_stage = 0;

#if defined(__ARM_NEON)
		if (d->n_stages == 3 && n >= 16) {
			struct stage *s1 = &d->st[1];
			int n16 = n & ~15;

			mix_and_halve0_neon(s0, w, d->nco_re + nco_off, d->nco_im + nco_off, n16,
					    d->nco_n, d->dc_i, d->dc_q,
					    s1->ev_re + 2 * s1->n_side - 1, s1->od_re + s1->n_side,
					    s1->ev_im + 2 * s1->n_side - 1, s1->od_im + s1->n_side);
			if (n > n16) {
				int rem = n - n16;

				mix_to_pairs(w + n16, d->nco_re + nco_off + n16, d->nco_im + nco_off + n16, rem,
					     d->dc_i, d->dc_q,
					     s0->ev_re + 2 * s0->n_side - 1, s0->od_re + s0->n_side,
					     s0->ev_im + 2 * s0->n_side - 1, s0->od_im + s0->n_side);
				halve_to_next_at(s0, rem / 2, s1, n16 / 4);
			}
			start_stage = 1;
		} else
#endif
		{
			mix_to_pairs(w, d->nco_re + nco_off, d->nco_im + nco_off, n, d->dc_i, d->dc_q,
				     s0->ev_re + 2 * s0->n_side - 1, s0->od_re + s0->n_side,
				     s0->ev_im + 2 * s0->n_side - 1, s0->od_im + s0->n_side);
		}
		/* The ring is the radio's to write: had it come round meanwhile, these are not the samples. */
		if (!ring_slice(d->v, seq)) {
			d->lapped = 1;
			return 0;
		}
		d->in_pos += n;
		d->converted += n;
		d->out_at = 0;
		d->out_have = 0;
		m = start_stage ? n / 4 : n / 2;
		for (int i = start_stage; i < d->n_stages; i++, m /= 2) {
			struct stage *s = &d->st[i], *next = i + 1 < d->n_stages ? &d->st[i + 1] : NULL;

			if (!next) {
				halve(s, m, d->out_re, d->out_im);
				d->out_have = m;
				break;
			}
			halve_to_next_at(s, m, next, 0);
		}
	}
	return 1;
}

int ddc_fill(void *ctx, cf *dst, int max)
{
	struct ddc *d = ctx;
	int avail = d->out_have - d->out_at, n, i = 0;

	while (avail <= 0) {
		if (!more(d, max))
			return 0;
		avail = d->out_have - d->out_at;
	}
	n = avail < max ? avail : max;
	{
		const float *restrict re = d->out_re + d->out_at;
		const float *restrict im = d->out_im + d->out_at;
#if defined(__ARM_NEON)
		float *dst_f = (float *)(void *)dst;

		for (; i + 4 <= n; i += 4) {
			float32x4x2_t v = { .val = { vld1q_f32(re + i), vld1q_f32(im + i) } };

			vst2q_f32(dst_f + 2 * i, v);
		}
#endif
		for (; i < n; i++)
			dst[i] = re[i] + I * im[i];
	}
	d->out_at += n;
	if (d->out_at == d->out_have)
		d->out_at = d->out_have = 0;
	d->out_pos += n;
	return n;
}

void ddc_skip(void *ctx, int64_t count)
{
	struct ddc *d = ctx;
	cf drop[SETTLE];
	int64_t pending = d->out_have - d->out_at, jump;

	if (count <= pending + SETTLE) {
		/* less than the filters hold: made and dropped */
		while (count > 0) {
			int got = ddc_fill(d, drop, count < SETTLE ? (int)count : SETTLE);

			if (!got)
				break;
			count -= got;
		}
		return;
	}
	/* The stream's sample out_pos + pending is the capture's in_pos (less the delay, which
	 * stays): pass over the capture, let the filters fill again, drop what they make meanwhile. */
	jump = count - pending - SETTLE;
	d->in_pos += jump * d->decim;
	d->out_pos += pending + jump;
	reset(d);
	for (int left = SETTLE; left > 0;) {
		int got = ddc_fill(d, drop, left);

		if (!got) {
			d->out_pos += left;
			break;
		}
		left -= got;
	}
}
