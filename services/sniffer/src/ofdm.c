// SPDX-License-Identifier: MIT
/* The OFDM receiver (wifi.h): clause 17 PPDUs at 6 to 54 Mbit/s, and HT mixed format with one
 * spatial stream in 20 MHz (IEEE Std 802.11, clauses 17 and 19).
 *
 * Optimizations:
 *   - In-place 64-pt split-rail radix-4/2 DIT FFT with ARM64 NEON vector butterflies (replaces
 *     scalar kiss_fft in symbol_fft).
 *   - ARM64 NEON 64-tap complex dot product for the 128-point LTF preamble search.
 *   - Register-based 7-bit LFSR descrambler (zero modulo operations per bit).
 *   - Optional pre-PSDU header_peek short-circuit (skips HT-LTF + data symbols + Viterbi on
 *     HT A-MPDUs and <28-byte control frames in management-only / wardriving mode).
 */
#include <math.h>
#include <stdlib.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "viterbi.h"
#include "wifi.h"

#define N_FFT 64
#define SYM 80			/* samples: a symbol behind its 0.8 us guard interval */
#define SYM_SGI 72
#define BACKOFF 3		/* the transform's window starts this far inside the guard interval */
#define REPEAT_MIN 41		/* of SIGNAL's 48 coded bits, for the next symbol to be its repeat */
#define STF_LEN 160
#define TWO_PI 6.283185307179586

#define MAX_BITS (8 * WIFI_PSDU_MAX + 16 + 6 + 312)
#define MAX_CODED (2 * MAX_BITS)

struct rate {
	uint8_t n_bpsc, num, den;
	uint16_t r500;
};

/* L-SIG RATE, R1 (sent first) as bit 0. */
static const struct rate lsig_rates[16] = {
	[0xb] = { 1, 1, 2, 12 }, [0xf] = { 1, 3, 4, 18 }, [0xa] = { 2, 1, 2, 24 }, [0xe] = { 2, 3, 4, 36 },
	[0x9] = { 4, 1, 2, 48 }, [0xd] = { 4, 3, 4, 72 }, [0x8] = { 6, 2, 3, 96 }, [0xc] = { 6, 3, 4, 108 },
};
static const struct rate ht_rates[8] = {
	{ 1, 1, 2, 0 }, { 2, 1, 2, 0 }, { 2, 3, 4, 0 }, { 4, 1, 2, 0 },
	{ 4, 3, 4, 0 }, { 6, 2, 3, 0 }, { 6, 3, 4, 0 }, { 6, 5, 6, 0 },
};

/* The long training symbol, subcarriers -26 .. 26 (17.3.3), and HT's outer four (19.3.9.4.6). */
static const int8_t ltf_seq[53] = {
	1, 1, -1, -1, 1, 1, -1, 1, -1, 1, 1, 1, 1, 1, 1, -1, -1, 1, 1, -1, 1, -1, 1, 1, 1, 1,
	0, 1, -1, -1, 1, 1, -1, 1, -1, 1, -1, -1, -1, -1, -1, 1, 1, -1, -1, 1, -1, 1, -1, 1, 1, 1, 1,
};
static const int8_t pilot_k[4] = { -21, -7, 7, 21 };
static const int8_t pilot_base[4] = { 1, 1, 1, -1 };

struct ofdm {
	uint8_t bitrev[N_FFT];
	float tw_re[N_FFT], tw_im[N_FFT];	/* contiguous per-stage twiddles at offset half */
	cf ltf_time[N_FFT];			/* one period of the long training symbol, conjugated */
	float ltf_energy;
	int8_t ltf[N_FFT], ht_ltf[N_FFT];	/* by transform bin */
	int8_t polarity[127];
	uint8_t data_bin[48], ht_data_bin[52];
	uint16_t *map[2][7];			/* [HT][bits per subcarrier]: where coded bit k was sent */
	struct viterbi *vit;
	int8_t *soft, *dep;
	uint8_t *bits, *psdu;
};

struct track {
	double cfo, eps;	/* carrier offset, Hz; the clock offset it implies (a fraction) */
	double toff;		/* how late our window is against the symbol, samples, beyond `shift` */
	int shift;		/* whole samples the window has been moved by */
	int64_t ref;		/* the sample at which the derotation's phase is 0 */
};

static int bin_of(int k)
{
	return k & (N_FFT - 1);
}

static uint16_t *make_map(int n_bpsc, int n_sd, int n_col)
{
	int n = n_sd * n_bpsc, s = n_bpsc / 2 > 1 ? n_bpsc / 2 : 1, n_row = n / n_col;
	uint16_t *map = malloc((size_t)n * sizeof(*map));

	for (int k = 0; map && k < n; k++) {
		int i = n_row * (k % n_col) + k / n_col;

		map[k] = (uint16_t)(s * (i / s) + (i + n - n_col * i / n) % s);
	}
	return map;
}

/* In-place 64-pt split-rail radix-4/2 DIT forward FFT. */
static void fft64(const struct ofdm *o, float *restrict re, float *restrict im)
{
#if defined(__ARM_NEON)
	for (int i = 0; i < N_FFT; i += 16) {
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
		const float32x4_t wr = vld1q_f32(o->tw_re + 4), wi = vld1q_f32(o->tw_im + 4);

		for (int i = 0; i < N_FFT; i += 8) {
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
	{
		const float32x4_t wr0 = vld1q_f32(o->tw_re + 8), wi0 = vld1q_f32(o->tw_im + 8);
		const float32x4_t wr1 = vld1q_f32(o->tw_re + 12), wi1 = vld1q_f32(o->tw_im + 12);

		for (int i = 0; i < N_FFT; i += 16) {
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
	for (int len = 32; len <= N_FFT; len <<= 1) {
		const int half = len >> 1;
		const float *restrict wr_tab = o->tw_re + half;
		const float *restrict wi_tab = o->tw_im + half;

		for (int i = 0; i < N_FFT; i += len) {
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
	for (int i = 0; i < N_FFT; i += 4) {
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
	for (int len = 8; len <= N_FFT; len <<= 1) {
		const int half = len >> 1;
		const float *restrict wr_tab = o->tw_re + half;
		const float *restrict wi_tab = o->tw_im + half;

		for (int i = 0; i < N_FFT; i += len) {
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

void ofdm_free(struct ofdm *o)
{
	if (!o)
		return;
	for (int ht = 0; ht < 2; ht++)
		for (int b = 0; b < 7; b++)
			free(o->map[ht][b]);
	viterbi_free(o->vit);
	free(o->soft);
	free(o->dep);
	free(o->bits);
	free(o->psdu);
	free(o);
}

struct ofdm *ofdm_new(void)
{
	static const int bpsc[4] = { 1, 2, 4, 6 };
	struct ofdm *o = calloc(1, sizeof(*o));
	float freq[N_FFT] = { 0 };
	unsigned int x = 0x7f;
	int n = 0, m = 0;

	if (!o)
		return NULL;
	o->vit = viterbi_new(MAX_BITS);
	o->soft = malloc(MAX_CODED);
	o->dep = malloc(MAX_CODED);
	o->bits = malloc(MAX_BITS);
	o->psdu = malloc(WIFI_PSDU_MAX + 8);
	for (int i = 0; i < 4; i++) {
		o->map[0][bpsc[i]] = make_map(bpsc[i], 48, 16);
		o->map[1][bpsc[i]] = make_map(bpsc[i], 52, 13);
	}
	if (!o->vit || !o->soft || !o->dep || !o->bits || !o->psdu ||
	    !o->map[0][1] || !o->map[0][2] || !o->map[0][4] || !o->map[0][6] ||
	    !o->map[1][1] || !o->map[1][2] || !o->map[1][4] || !o->map[1][6]) {
		ofdm_free(o);
		return NULL;
	}
	for (int i = 0; i < N_FFT; i++) {
		int r = 0;

		for (int b = 0; b < 6; b++)
			r = (r << 1) | ((i >> b) & 1);
		o->bitrev[i] = (uint8_t)r;
	}
	for (int half = 4; half < N_FFT; half <<= 1) {
		for (int j = 0; j < half; j++) {
			double a = -TWO_PI * (double)j / (double)(2 * half);

			o->tw_re[half + j] = (float)cos(a);
			o->tw_im[half + j] = (float)sin(a);
		}
	}
	for (int k = -28; k <= 28; k++) {
		int legacy = k >= -26 && k <= 26 ? ltf_seq[k + 26] : 0;
		int pilot = k == -21 || k == -7 || k == 7 || k == 21;

		o->ltf[bin_of(k)] = (int8_t)legacy;
		o->ht_ltf[bin_of(k)] = (int8_t)(legacy ? legacy : k == -28 || k == -27 ? 1 : k ? -1 : 0);
		freq[bin_of(k)] = (float)legacy;
		if (k && !pilot) {
			o->ht_data_bin[m++] = (uint8_t)bin_of(k);
			if (legacy)
				o->data_bin[n++] = (uint8_t)bin_of(k);
		}
	}
	/* Unscaled IDFT of freq[] (matching kiss_fft inverse): time[i] = sum_k freq[k] * e^{+j 2 pi k i / 64}. */
	for (int i = 0; i < N_FFT; i++) {
		double sr = 0, si = 0;

		for (int k = 0; k < N_FFT; k++) {
			if (freq[k] == 0.0f)
				continue;
			double a = TWO_PI * (double)(k * i) / (double)N_FFT;

			sr += (double)freq[k] * cos(a);
			si += (double)freq[k] * sin(a);
		}
		o->ltf_time[i] = (float)sr - I * (float)si;
		o->ltf_energy += (float)(sr * sr + si * si);
	}
	/* The pilots' polarity: the scrambler's sequence from the all-ones state (17.3.5.10). */
	for (int i = 0; i < 127; i++) {
		unsigned int fb = ((x >> 3) ^ (x >> 6)) & 1u;

		o->polarity[i] = fb ? -1 : 1;
		x = ((x << 1) | fb) & 0x7fu;
	}
	return o;
}

/* The 64 samples from `at` on, the carrier offset taken out, transformed; then the slope that
 * the window's fractional lateness leaves across the subcarriers. 0, or -1 at the stream's end. */
static int symbol_fft(struct ofdm *o, struct cstream *s, const struct track *t, int64_t at, cf *y)
{
	const cf *x = cs_window(s, at + t->shift, N_FFT);
	double phase = -TWO_PI * fmod(t->cfo * (double)(at + t->shift - t->ref) / WIFI_FS, 1.0);
	double step = -TWO_PI * t->cfo / WIFI_FS, slope = -TWO_PI * t->toff / N_FFT;
	float wr = (float)cos(phase), wi = (float)sin(phase);
	float dwr = (float)cos(step), dwi = (float)sin(step);
	float re[N_FFT], im[N_FFT];

	if (!x)
		return -1;
#if defined(__ARM_NEON)
	{
		const float *xf = (const float *)(const void *)x;
		float dr[N_FFT], di[N_FFT];
		float w0r = wr, w0i = wi;
		float w1r = w0r * dwr - w0i * dwi, w1i = w0r * dwi + w0i * dwr;
		float w2r = w1r * dwr - w1i * dwi, w2i = w1r * dwi + w1i * dwr;
		float w3r = w2r * dwr - w2i * dwi, w3i = w2r * dwi + w2i * dwr;
		float step4_r = (float)cos(4.0 * step), step4_i = (float)sin(4.0 * step);
		float32x4_t vwr = { w0r, w1r, w2r, w3r };
		float32x4_t vwi = { w0i, w1i, w2i, w3i };
		const float32x4_t vsr = vdupq_n_f32(step4_r), vsi = vdupq_n_f32(step4_i);

		for (int i = 0; i < N_FFT; i += 4) {
			float32x4x2_t xv = vld2q_f32(xf + 2 * i);
			float32x4_t rr = vfmsq_f32(vmulq_f32(xv.val[0], vwr), xv.val[1], vwi);
			float32x4_t ri = vfmaq_f32(vmulq_f32(xv.val[0], vwi), xv.val[1], vwr);
			float32x4_t nwr = vfmsq_f32(vmulq_f32(vwr, vsr), vwi, vsi);
			float32x4_t nwi = vfmaq_f32(vmulq_f32(vwr, vsi), vwi, vsr);

			vst1q_f32(dr + i, rr);
			vst1q_f32(di + i, ri);
			vwr = nwr;
			vwi = nwi;
		}
		for (int i = 0; i < N_FFT; i++) {
			unsigned int r = o->bitrev[i];

			re[r] = dr[i];
			im[r] = di[i];
		}
	}
#else
	for (int i = 0; i < N_FFT; i++) {
		float xr = crealf(x[i]), xi = cimagf(x[i]);
		unsigned int r = o->bitrev[i];

		re[r] = xr * wr - xi * wi;
		im[r] = xr * wi + xi * wr;
		float nwr = wr * dwr - wi * dwi;
		float nwi = wr * dwi + wi * dwr;

		wr = nwr;
		wi = nwi;
	}
#endif
	fft64(o, re, im);
#if defined(__ARM_NEON)
	{
		float *yf = (float *)(void *)y;

		for (int k = 0; k < N_FFT; k += 4) {
			float32x4x2_t v = { .val = { vld1q_f32(re + k), vld1q_f32(im + k) } };

			vst2q_f32(yf + 2 * k, v);
		}
	}
#else
	for (int k = 0; k < N_FFT; k++)
		y[k] = re[k] + I * im[k];
#endif
	if (t->toff != 0.0) {
		cf r = (float)cos(slope) + I * (float)sin(slope), p = r;

		for (int k = 1; k <= 28; k++) {
			y[k] *= p;
			y[N_FFT - k] *= conjf(p);
			p *= r;
		}
	}
	return 0;
}

/* One symbol further: the window slides with the clock offset. */
static void advance(struct track *t, int samples)
{
	t->toff += t->eps * samples;
	if (t->toff > 0.5) {
		t->toff -= 1.0;
		t->shift -= 1;
	} else if (t->toff < -0.5) {
		t->toff += 1.0;
		t->shift += 1;
	}
}

static inline int8_t clamp8(float v)
{
	return (int8_t)lrintf(fminf(fmaxf(v, -127.0f), 127.0f));
}

/* One symbol's soft bits, in the order they were coded. */
static float demap(const cf *y, const cf *h, const float *h2, float inv_n0, const uint8_t *bins,
		   int n_bins, const float *sign, int n_bpsc, int q_axis, const uint16_t *map, int8_t *out)
{
	static const float dist[7] = { 0, 1.0f, 0.70710678f, 0, 0.31622777f, 0, 0.15430335f };
	float d = dist[n_bpsc], g = 8.0f * d * inv_n0, on_i = 0, on_q = 0;
	int8_t raw[52 * 6];
	cf cpe = 0;
	int half = n_bpsc / 2;

	for (int p = 0; p < 4; p++) {
		int b = bin_of(pilot_k[p]);

		cpe += y[b] * conjf(h[b]) * sign[p];
	}
	cpe = cabsf(cpe) > 0 ? conjf(cpe) / cabsf(cpe) : 1.0f;
	for (int c = 0; c < n_bins; c++) {
		int b = bins[c];
		cf v = y[b] * conjf(h[b]) * cpe;
		float a = h2[b], vi = crealf(v), vq = cimagf(v);
		int8_t *r = raw + c * n_bpsc;

		on_i += vi * vi;
		on_q += vq * vq;
		if (n_bpsc == 1) {
			r[0] = clamp8(g * (q_axis ? vq : vi));
			continue;
		}
		for (int axis = 0; axis < 2; axis++) {
			float u = axis ? vq : vi, m = fabsf(u);

			r[0] = clamp8(g * u);
			if (half == 2) {
				r[1] = clamp8(g * (2 * d * a - m));
			} else if (half == 3) {
				r[1] = clamp8(g * (4 * d * a - m));
				r[2] = clamp8(g * (2 * d * a - fabsf(m - 4 * d * a)));
			}
			r += half;
		}
	}
	for (int k = 0; k < n_bins * n_bpsc; k++)
		out[k] = raw[map[k]];
	return on_i + on_q > 0 ? (on_q - on_i) / (on_q + on_i) : 0;
}

static void pilot_signs(const struct ofdm *o, int n, int rotate, float *sign)
{
	const int pol = o->polarity[n % 127];

	for (int p = 0; p < 4; p++)
		sign[p] = (float)(pilot_base[(p + rotate) & 3] * pol);
}

/* The punctured positions back as unknowns: `coded` soft bits as 2 * nbits. */
static void depuncture(const int8_t *coded, int nbits, int num, int den, int8_t *out)
{
	if (den == 2) {
		memcpy(out, coded, (size_t)(2 * nbits));
		return;
	}
	static const uint8_t keep23[4] = { 1, 1, 1, 0 };
	static const uint8_t keep34[6] = { 1, 1, 1, 0, 0, 1 };
	static const uint8_t keep56[10] = { 1, 1, 1, 0, 0, 1, 1, 0, 0, 1 };
	const uint8_t *keep = den == 3 ? keep23 : den == 4 ? keep34 : keep56;
	int period = 2 * num, at = 0, p = 0;

	for (int i = 0; i < 2 * nbits; i++) {
		out[i] = keep[p] ? coded[at++] : 0;
		if (++p == period)
			p = 0;
	}
}

/* The DATA field's bits to octets: the scrambler found from SERVICE's first seven bits, which
 * were zeros (17.3.5.5), SERVICE passed over. */
static void descramble(const uint8_t *bits, int length, uint8_t *psdu)
{
	uint32_t reg;

	if (length < 1 || length > WIFI_PSDU_MAX)
		return;
	reg = ((uint32_t)(bits[0] & 1u) << 6) | ((uint32_t)(bits[1] & 1u) << 5) |
	      ((uint32_t)(bits[2] & 1u) << 4) | ((uint32_t)(bits[3] & 1u) << 3) |
	      ((uint32_t)(bits[4] & 1u) << 2) | ((uint32_t)(bits[5] & 1u) << 1) |
	      (uint32_t)(bits[6] & 1u);
	for (int i = 7; i < 16; i++) {
		uint32_t s = ((reg >> 3) ^ (reg >> 6)) & 1u;

		reg = ((reg << 1) | s) & 0x7fu;
	}
	for (int byte = 0; byte < length; byte++) {
		const uint8_t *b = bits + 16 + byte * 8;
		uint8_t oct = 0;

		for (int bit = 0; bit < 8; bit++) {
			uint32_t s = ((reg >> 3) ^ (reg >> 6)) & 1u;

			reg = ((reg << 1) | s) & 0x7fu;
			oct |= (uint8_t)(((b[bit] ^ s) & 1u) << bit);
		}
		psdu[byte] = oct;
	}
}

/* The DATA field's symbols `from` up to `to` (counted from 0, the field beginning at `at`), as
 * soft bits behind those of the symbols before. 0; -1: the stream ended. */
static int data_symbols(struct ofdm *o, struct cstream *s, struct track *t, int64_t at, int from, int to,
			int sym_len, const cf *h, const float *h2, float inv_n0, const struct rate *r, int ht,
			int pilot0)
{
	const uint8_t *bins = ht ? o->ht_data_bin : o->data_bin;
	int n_bins = ht ? 52 : 48, n_cbps = n_bins * r->n_bpsc;
	cf y[N_FFT];
	float sign[4];

	for (int n = from; n < to; n++) {
		if (symbol_fft(o, s, t, at + (int64_t)n * sym_len + (sym_len - N_FFT) - BACKOFF, y))
			return -1;
		pilot_signs(o, pilot0 + n, ht ? n : 0, sign);
		demap(y, h, h2, inv_n0, bins, n_bins, sign, r->n_bpsc, 0, o->map[ht][r->n_bpsc],
		      o->soft + (size_t)n * n_cbps);
		advance(t, sym_len);
		cs_release(s, at + (int64_t)n * sym_len - 2 * SYM);
	}
	return 0;
}

/* The first `n_dec` bits of the DATA field out of the soft bits collected, to `length` octets
 * behind SERVICE. end_state: 0 when n_dec ends with the field's tail, -1 when it stops short of
 * it (viterbi.h). */
static void data_decode(struct ofdm *o, const struct rate *r, int n_dec, int end_state, int length, uint8_t *psdu)
{
	depuncture(o->soft, n_dec, r->num, r->den, o->dep);
	viterbi_decode(o->vit, o->dep, n_dec, o->bits, end_state);
	descramble(o->bits, length, psdu);
}

static unsigned int field(const uint8_t *bits, int from, int count)
{
	unsigned int v = 0;

	for (int i = 0; i < count; i++)
		v |= (unsigned int)(bits[from + i] & 1u) << i;
	return v;
}

int64_t ofdm_receive(struct ofdm *o, struct cstream *s, int64_t plateau, cf acorr,
		     const struct wifi_cfg *cfg, wifi_ppdu_fn fn, void *ctx)
{
	struct wifi_ppdu p = { 0 };
	struct track t = { 0 };
	const struct rate *r;
	const cf *x;
	cf y[N_FFT], y2[N_FFT], h[N_FFT], w, dw, sum;
	float h2[N_FFT], sign[4], best = 0, power = 0, noise = 0, gain = 0, inv_n0, q1, q2;
	int8_t sig[48], sig2[96], rep[48];
	uint8_t bits[48], again[48];
	double coarse = -(double)cargf(acorr) * WIFI_FS / (TWO_PI * 16);
	/* The search's plateau begins up to some thirty samples before the field does (once most
	 * of its window repeats) or, in noise, a little after: the first long symbol is looked for
	 * from 24 samples before where the plateau puts it to 40 after. */
	int64_t w0 = plateau + STF_LEN + 32 - 24, t1 = 0, sig_at, at;
	int n_sym, n_lsym, rate_code, parity = 0, same = 0, sym_len, ht, n_peek = 0;
	const int span = 2 * N_FFT;

	/* The long training field: both periods against the known symbol, over where the short
	 * one's end can lie. */
	x = cs_window(s, w0, span + N_FFT);
	if (!x)
		return -1;
	{
		float r1_mag2[2 * N_FFT];
		float ref_re[N_FFT], ref_im[N_FFT];
		double step = -TWO_PI * coarse / WIFI_FS;

		/* the known symbol as it would arrive with the carrier offset on it: once, not at
		 * every place it is looked for */
		dw = (float)cos(step) + I * (float)sin(step);
		w = 1.0f;
		for (int i = 0; i < N_FFT; i++) {
			cf rv = w * o->ltf_time[i];

			ref_re[i] = crealf(rv);
			ref_im[i] = cimagf(rv);
			w *= dw;
		}
#if defined(__ARM_NEON)
		const float *xf = (const float *)(const void *)x;
		float xre[2 * N_FFT + N_FFT], xim[2 * N_FFT + N_FFT];

		for (int i = 0; i < span + N_FFT; i += 4) {
			float32x4x2_t xv = vld2q_f32(xf + 2 * i);

			vst1q_f32(xre + i, xv.val[0]);
			vst1q_f32(xim + i, xv.val[1]);
		}
		for (int n = 0; n < span; n += 2) {
			float32x4_t ar0 = vdupq_n_f32(0.0f), ai0 = vdupq_n_f32(0.0f);
			float32x4_t ar1 = vdupq_n_f32(0.0f), ai1 = vdupq_n_f32(0.0f);

			for (int i = 0; i < N_FFT; i += 4) {
				float32x4_t rr = vld1q_f32(ref_re + i);
				float32x4_t ri = vld1q_f32(ref_im + i);
				float32x4_t xr0 = vld1q_f32(xre + n + i), xi0 = vld1q_f32(xim + n + i);
				float32x4_t xr1 = vld1q_f32(xre + n + 1 + i), xi1 = vld1q_f32(xim + n + 1 + i);

				ar0 = vfmsq_f32(vfmaq_f32(ar0, xr0, rr), xi0, ri);
				ai0 = vfmaq_f32(vfmaq_f32(ai0, xr0, ri), xi0, rr);
				ar1 = vfmsq_f32(vfmaq_f32(ar1, xr1, rr), xi1, ri);
				ai1 = vfmaq_f32(vfmaq_f32(ai1, xr1, ri), xi1, rr);
			}
			float sr0 = vaddvq_f32(ar0), si0 = vaddvq_f32(ai0);
			float sr1 = vaddvq_f32(ar1), si1 = vaddvq_f32(ai1);

			r1_mag2[n] = sr0 * sr0 + si0 * si0;
			r1_mag2[n + 1] = sr1 * sr1 + si1 * si1;
		}
#else
		for (int n = 0; n < span; n++) {
			float sr = 0, si = 0;
			const cf *xn = x + n;

			for (int i = 0; i < N_FFT; i++) {
				float xr = crealf(xn[i]), xi = cimagf(xn[i]);

				sr += xr * ref_re[i] - xi * ref_im[i];
				si += xr * ref_im[i] + xi * ref_re[i];
			}
			r1_mag2[n] = sr * sr + si * si;
		}
#endif
		for (int n = 0; n < span - N_FFT; n++) {
			float m = r1_mag2[n] + r1_mag2[n + N_FFT];

			if (m > best) {
				best = m;
				t1 = w0 + n;
			}
		}
	}
	x = cs_window(s, t1, 2 * N_FFT);
	if (!x)
		return -1;
	sum = 0;
	for (int i = 0; i < N_FFT; i++) {
		sum += x[i] * conjf(x[i + N_FFT]);
		power += crealf(x[i] * conjf(x[i])) + crealf(x[i + N_FFT] * conjf(x[i + N_FFT]));
	}
	power /= 2 * N_FFT;
	/* Is it a long training field at all? What only repeats every 16 samples is not. */
	if (best < 0.2f * 2 * N_FFT * o->ltf_energy * power)
		return plateau + STF_LEN / 2;
	/* The rest of the offset, from the two periods as received: within +-156 kHz of the coarse
	 * one, which is how far 64 samples tell a frequency apart. */
	{
		double turn = fmod(coarse * N_FFT / WIFI_FS, 1.0);
		double fine = -(double)cargf(sum) / TWO_PI - turn;

		fine -= floor(fine + 0.5);
		t.cfo = coarse + fine * WIFI_FS / N_FFT;
	}
	t.eps = cfg->carrier_hz > 0 ? t.cfo / cfg->carrier_hz : 0;
	t.ref = t1;

	if (symbol_fft(o, s, &t, t1 - BACKOFF, y) || symbol_fft(o, s, &t, t1 + N_FFT - BACKOFF, y2))
		return -1;
	for (int k = -26; k <= 26; k++) {
		int b = bin_of(k);

		if (!k)
			continue;
		h[b] = (y[b] + y2[b]) * (0.5f * o->ltf[b]);
		h2[b] = crealf(h[b] * conjf(h[b]));
		gain += h2[b];
		noise += crealf((y[b] - y2[b]) * conjf(y[b] - y2[b]));
	}
	gain /= 52;
	noise = noise / (2 * 52) + 1e-9f * gain;
	inv_n0 = 1.0f / noise;

	p.start = t1 - 32 - STF_LEN;
	p.power = power;
	/* per subcarrier in use; the channel estimate carries half a symbol's noise of its own */
	p.snr_db = 10.0f * log10f(fmaxf(gain - 0.5f * noise, 0.05f * noise) / noise);
	p.cfo_hz = (float)t.cfo;

	/* SIGNAL (17.3.4): RATE, a reserved bit, LENGTH, parity, tail. */
	sig_at = t1 + 2 * N_FFT;
	if (symbol_fft(o, s, &t, sig_at + 16 - BACKOFF, y))
		return -1;
	pilot_signs(o, 0, 0, sign);
	demap(y, h, h2, inv_n0, o->data_bin, 48, sign, 1, 0, o->map[0][1], sig);
	advance(&t, SYM);
	memset(o->dep, 0, 48);
	memcpy(o->dep, sig, 48);
	viterbi_decode(o->vit, o->dep, 24, bits, 0);
	rate_code = (int)field(bits, 0, 4);
	r = &lsig_rates[rate_code];
	for (int i = 0; i < 18; i++)
		parity ^= bits[i];
	p.l_length = (uint16_t)field(bits, 5, 12);
	if (!r->n_bpsc || bits[4] || parity || !p.l_length)
		return plateau + STF_LEN / 2;
	p.rate_500k = r->r500;
	p.length = p.l_length;
	n_lsym = (16 + 8 * p.l_length + 6 + (48 * r->n_bpsc * r->num / r->den) - 1) / (48 * r->n_bpsc * r->num / r->den);
	at = sig_at + SYM;
	p.format = WIFI_FMT_OFDM;
	p.psdu_start = at;
	p.end = at + (int64_t)n_lsym * SYM;
	n_sym = n_lsym;
	sym_len = SYM;

	/* At 6 Mbit/s the next two symbols say whether this is a later format (19.3.9.4.3 and its
	 * successors): seen through SIGNAL's own modulation. */
	if (r->r500 == 12 && n_lsym >= 2) {
		if (symbol_fft(o, s, &t, at + 16 - BACKOFF, y))
			goto truncated;
		pilot_signs(o, 1, 0, sign);
		q1 = demap(y, h, h2, inv_n0, o->data_bin, 48, sign, 1, 0, o->map[0][1], rep);
		demap(y, h, h2, inv_n0, o->data_bin, 48, sign, 1, 1, o->map[0][1], sig2);
		viterbi_encode(bits, 24, again);
		for (int i = 0; i < 48; i++)
			same += rep[i] && (rep[i] > 0) == again[i];
		{
			struct track t2 = t;

			advance(&t2, SYM);
			if (symbol_fft(o, s, &t2, at + SYM + 16 - BACKOFF, y2))
				goto truncated;
			pilot_signs(o, 2, 0, sign);
			q2 = demap(y2, h, h2, inv_n0, o->data_bin, 48, sign, 1, 1, o->map[0][1], sig2 + 48);
		}
		if (q1 > 0.3f) {
			unsigned int mcs, crc = 0;
			uint8_t hb[48];

			p.format = WIFI_FMT_HT_MF;
			p.why = WIFI_WHY_UNSUPPORTED;
			memcpy(o->dep, sig2, 96);
			viterbi_decode(o->vit, o->dep, 48, hb, 0);
			for (int i = 0; i < 8; i++)
				crc |= (unsigned int)hb[34 + i] << (7 - i);
			mcs = field(hb, 0, 7);
			if (crc == wifi_crc8(hb, 34) && hb[26]) {
				p.ht_sig_ok = 1;
				p.mcs = (uint8_t)mcs;
				p.cbw40 = hb[7];
				p.length = field(hb, 8, 16);
				p.aggregation = hb[27];
				p.stbc = (uint8_t)field(hb, 28, 2);
				p.ldpc = hb[30];
				p.short_gi = hb[31];
				if (mcs < 8 && !p.cbw40 && !p.stbc && !p.ldpc && !field(hb, 32, 2) && p.length) {
					int n_dbps = 52 * ht_rates[mcs].n_bpsc * ht_rates[mcs].num / ht_rates[mcs].den;
					int64_t ltf_at = at + 2 * SYM + SYM;	/* behind HT-SIG and HT-STF */

					r = &ht_rates[mcs];
					n_sym = (8 * (int)p.length + 16 + 6 + n_dbps - 1) / n_dbps;
					sym_len = p.short_gi ? SYM_SGI : SYM;
					/* what L-SIG covers is the longer of the two, and the truth */
					if (ltf_at + SYM + (int64_t)n_sym * sym_len > p.end + SYM)
						return plateau + STF_LEN / 2;
					p.psdu_start = ltf_at + SYM;
					if (cfg->header_peek) {
						int why = cfg->header_peek(ctx, &p);

						if (why) {
							p.why = (uint8_t)why;
							fn(ctx, &p, NULL);
							return p.end;
						}
					}
					advance(&t, 3 * SYM);
					if (symbol_fft(o, s, &t, ltf_at + 16 - BACKOFF, y))
						goto truncated;
					advance(&t, SYM);
					for (int k = -28; k <= 28; k++) {
						int b = bin_of(k);

						if (k) {
							h[b] = y[b] * (float)o->ht_ltf[b];
							h2[b] = crealf(h[b] * conjf(h[b]));
						}
					}
					at = ltf_at + SYM;
					p.why = WIFI_WHY_DECODED;
				}
			}
		} else if (same >= REPEAT_MIN) {
			p.format = p.l_length % 3 ? WIFI_FMT_HE : WIFI_FMT_EHT;
			p.why = WIFI_WHY_UNSUPPORTED;
		} else if (q2 > 0.3f) {
			p.format = WIFI_FMT_VHT;
			p.why = WIFI_WHY_UNSUPPORTED;
		}
	}
	if (p.why != WIFI_WHY_DECODED) {
		fn(ctx, &p, NULL);
		return p.end;
	}
	ht = p.format == WIFI_FMT_HT_MF;
	if (!ht && cfg->header_peek) {
		int why = cfg->header_peek(ctx, &p);

		if (why) {
			p.why = (uint8_t)why;
			fn(ctx, &p, NULL);
			return p.end;
		}
	}
	if (cfg->peek) {
		int n_dbps = (ht ? 52 : 48) * r->n_bpsc * r->num / r->den;
		int settle = 60 * r->den / (r->den - r->num);

		n_peek = (16 + 8 * WIFI_PEEK + settle + n_dbps - 1) / n_dbps;
		if (n_peek < n_sym) {
			uint8_t head[WIFI_PEEK];
			int why;

			if (data_symbols(o, s, &t, at, 0, n_peek, sym_len, h, h2, inv_n0, r, ht, ht ? 3 : 1))
				goto truncated;
			data_decode(o, r, n_peek * n_dbps, -1, WIFI_PEEK, head);
			why = cfg->peek(ctx, &p, head);
			if (why) {
				p.why = (uint8_t)why;
				fn(ctx, &p, NULL);
				return p.end;
			}
		} else {
			n_peek = 0;	/* no longer than that: read whole, and the caller's to judge */
		}
	}
	if (data_symbols(o, s, &t, at, n_peek, n_sym, sym_len, h, h2, inv_n0, r, ht, ht ? 3 : 1))
		goto truncated;
	data_decode(o, r, 16 + 8 * (int)p.length + 6, 0, (int)p.length, o->psdu);
	if (ht)
		p.end = at + (int64_t)n_sym * sym_len;
	fn(ctx, &p, o->psdu);
	return p.end;
truncated:
	p.why = WIFI_WHY_TRUNCATED;
	fn(ctx, &p, NULL);
	return -1;
}
