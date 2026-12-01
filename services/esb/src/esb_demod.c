// SPDX-License-Identifier: MIT
/* GFSK non-coherent quadrature discriminator and symbol slicer for ESB / XN297 (esb.h).
 *
 * Computes instantaneous frequency via fast arg(x[n] * conj(x[n-1])) ONCE per burst (4-lane
 * ARM64 NEON vectorized), estimates CFO via 2-means FSK rail midpoint clustering over active-
 * envelope samples [act_first, act_last], and slices each candidate symbol rate using a single
 * O(N) sliding-window pass over the active window.
 */
#include <math.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "esb.h"

#define MAX_SPS 32

/* Fast rational atan2f approximation (max error < 0.005 rad = 0.28 deg, ~8x faster than libm). */
static inline float fast_atan2f(float y, float x)
{
	const float pi = 3.14159265f;
	const float pi2 = 1.57079633f;
	float ax = fabsf(x), ay = fabsf(y);

	if (ax < 1e-20f && ay < 1e-20f)
		return 0.0f;
	float a = (ax < ay) ? (ax / ay) : (ay / ax);
	float s = a * a;
	float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;

	if (ay > ax)
		r = pi2 - r;
	if (x < 0.0f)
		r = pi - r;
	return y < 0.0f ? -r : r;
}

#if defined(__ARM_NEON)
static inline float32x4_t neon_atan2f(float32x4_t y, float32x4_t x)
{
	const float32x4_t v_zero = vdupq_n_f32(0.0f);
	const float32x4_t v_eps = vdupq_n_f32(1e-20f);
	const float32x4_t v_pi = vdupq_n_f32(3.14159265f);
	const float32x4_t v_pi2 = vdupq_n_f32(1.57079633f);
	const float32x4_t c0 = vdupq_n_f32(-0.0464964749f);
	const float32x4_t c1 = vdupq_n_f32(0.15931422f);
	const float32x4_t c2 = vdupq_n_f32(-0.327622764f);

	float32x4_t ax = vabsq_f32(x);
	float32x4_t ay = vabsq_f32(y);
	float32x4_t mn = vminq_f32(ax, ay);
	float32x4_t mx = vmaxq_f32(ax, ay);
	float32x4_t denom = vmaxq_f32(mx, v_eps);
	/* 1 Newton-Raphson step -> ~16-bit reciprocal accuracy (exceeds 0.005 rad polynomial). */
	float32x4_t inv = vrecpeq_f32(denom);

	inv = vmulq_f32(inv, vrecpsq_f32(denom, inv));
	float32x4_t a = vmulq_f32(mn, inv);
	float32x4_t s = vmulq_f32(a, a);
	float32x4_t poly = vmlaq_f32(c2, s, vmlaq_f32(c1, s, c0));
	float32x4_t r = vmlaq_f32(a, vmulq_f32(poly, s), a);

	r = vbslq_f32(vcgtq_f32(ay, ax), vsubq_f32(v_pi2, r), r);
	r = vbslq_f32(vcltq_f32(x, v_zero), vsubq_f32(v_pi, r), r);
	r = vbslq_f32(vcltq_f32(y, v_zero), vnegq_f32(r), r);
	return vbslq_f32(vcltq_f32(mx, v_eps), v_zero, r);
}
#endif

int esb_demod_prep(const cf *iq, int nsamp, float *freq, float *pwr,
		   double *mean_freq, float *mean_pwr, float *p_thr_out,
		   int *act_first_out, int *act_last_out)
{
	if (!iq || !freq || !pwr || nsamp < 4) {
		if (mean_freq)
			*mean_freq = 0.0;
		if (mean_pwr)
			*mean_pwr = 0.0f;
		if (p_thr_out)
			*p_thr_out = 0.0f;
		if (act_first_out)
			*act_first_out = 0;
		if (act_last_out)
			*act_last_out = 0;
		return 0;
	}

	int nf = nsamp - 1;
	float peak_p = 0.0f;
	int n = 0;

#if defined(__ARM_NEON)
	const float *iqf = (const float *)(const void *)iq;
	float32x4_t v_peak = vdupq_n_f32(0.0f);

	if (nf >= 8) {
		float32x4x2_t prev = vld2q_f32(iqf);

		for (; n + 8 <= nf; n += 4) {
			float32x4x2_t nxt = vld2q_f32(iqf + 2 * (n + 4));
			float32x4_t cur_r = vextq_f32(prev.val[0], nxt.val[0], 1);
			float32x4_t cur_i = vextq_f32(prev.val[1], nxt.val[1], 1);
			float32x4_t re = vmlaq_f32(vmulq_f32(cur_r, prev.val[0]), cur_i, prev.val[1]);
			float32x4_t im = vmlsq_f32(vmulq_f32(cur_i, prev.val[0]), cur_r, prev.val[1]);
			float32x4_t pv = vmlaq_f32(vmulq_f32(cur_r, cur_r), cur_i, cur_i);

			vst1q_f32(freq + n, neon_atan2f(im, re));
			vst1q_f32(pwr + n, pv);
			v_peak = vmaxq_f32(v_peak, pv);
			prev = nxt;
		}
	}
	for (; n + 4 <= nf; n += 4) {
		float32x4x2_t prev = vld2q_f32(iqf + 2 * n);
		float32x4x2_t cur = vld2q_f32(iqf + 2 * (n + 1));
		float32x4_t re = vmlaq_f32(vmulq_f32(cur.val[0], prev.val[0]), cur.val[1], prev.val[1]);
		float32x4_t im = vmlsq_f32(vmulq_f32(cur.val[1], prev.val[0]), cur.val[0], prev.val[1]);
		float32x4_t pv = vmlaq_f32(vmulq_f32(cur.val[0], cur.val[0]), cur.val[1], cur.val[1]);

		vst1q_f32(freq + n, neon_atan2f(im, re));
		vst1q_f32(pwr + n, pv);
		v_peak = vmaxq_f32(v_peak, pv);
	}
	peak_p = vmaxvq_f32(v_peak);
#endif
	for (; n < nf; n++) {
		float ar = crealf(iq[n + 1]), ai = cimagf(iq[n + 1]);
		float pr = crealf(iq[n]), pi_v = cimagf(iq[n]);
		float re = ar * pr + ai * pi_v;
		float im = ai * pr - ar * pi_v;
		float p = ar * ar + ai * ai;

		freq[n] = fast_atan2f(im, re);
		pwr[n] = p;
		if (p > peak_p)
			peak_p = p;
	}

	float p_thr = 0.20f * peak_p;
	float p_sum = 0.0f, f_sum = 0.0f;
	float f_min = 1e9f, f_max = -1e9f;
	int active_n = 0, valid_f_n = 0, act_first = 0, act_last = nf;

	while (act_first < nf && pwr[act_first] < p_thr)
		act_first++;
	while (act_last > act_first && pwr[act_last - 1] < p_thr)
		act_last--;
	if (act_first >= act_last) {
		act_first = 0;
		act_last = nf;
	}
	/* Stride to ~1000..2048 representative active samples using an odd stride coprime to
	 * 2/4/5/8/32 (preventing harmonic aliasing with sps or periodic packet spacings) and
	 * copy valid frequencies into an L1-resident buffer so 2-means runs in ~60 us. */
	int act_len = act_last - act_first;
	int step = act_len > 2048 ? (((act_len + 2047) / 2048) | 1) : 1;

	if (step > 1 && (step % 5) == 0)
		step += 2;
	float fbuf[2048];

	for (int i = act_first; i < act_last; i += step) {
		if (pwr[i] >= p_thr) {
			float f = freq[i];

			p_sum += pwr[i];
			active_n++;
			/* Ignore +-pi phase-wrap / inter-packet PA-turnaround spikes (> 1.5 MHz). */
			if (fabsf(f) <= 1.2f && valid_f_n < 2048) {
				fbuf[valid_f_n++] = f;
				f_sum += f;
				if (f < f_min)
					f_min = f;
				if (f > f_max)
					f_max = f;
			}
		}
	}

	double mean = 0.0;

	if (valid_f_n >= 4 && f_max > f_min + 1e-4f) {
		/* Initialize 2-means at the outlier-trimmed sample mean (NOT 0.5*(f_min+f_max),
		 * which a single +pi turnaround spike shifts into an empty region so 2-means
		 * clusters {all FSK bits} vs {spikes} and ruins CFO for the entire burst!). */
		float mid = f_sum / (float)valid_f_n;

		for (int iter = 0; iter < 8; iter++) {
			float lo_s = 0.0f, hi_s = 0.0f;
			int lo_n = 0, hi_n = 0;
			float max_dev = iter == 0 ? 1.2f : 0.60f;
			float dead = iter >= 2 ? 0.04f : 0.0f;

			for (int i = 0; i < valid_f_n; i++) {
				float f = fbuf[i];
				float d = fabsf(f - mid);

				if (d > max_dev || d < dead)
					continue;
				if (f <= mid) {
					lo_s += f;
					lo_n++;
				} else {
					hi_s += f;
					hi_n++;
				}
			}
			if (lo_n == 0 || hi_n == 0)
				break;
			float next_mid = 0.5f * (lo_s / (float)lo_n + hi_s / (float)hi_n);
			float delta = fabsf(next_mid - mid);

			mid = next_mid;
			if (iter >= 1 && delta < 0.002f)
				break;
		}
		mean = (double)mid;
	}

	if (mean_freq)
		*mean_freq = mean;
	if (mean_pwr)
		*mean_pwr = active_n > 0 ? (p_sum / (float)active_n) : 0.0f;
	if (p_thr_out)
		*p_thr_out = p_thr;
	if (act_first_out)
		*act_first_out = act_first;
	if (act_last_out)
		*act_last_out = act_last;
	return nf;
}

static inline float interp_f(const float *arr, int n, float pos)
{
	if (pos <= 0.0f)
		return arr[0];
	if (pos >= (float)(n - 1))
		return arr[n - 1];
	int i = (int)pos;
	float f = pos - (float)i;

	return arr[i] + f * (arr[i + 1] - arr[i]);
}

int esb_demod_slice(const float *freq, const float *pwr, int nf, int act_first, int act_last,
		    int sps, double mean_freq, float p_thr, uint8_t *bits, int max_bits, int *start_sample_out)
{
	if (!freq || !pwr || !bits || nf < sps || sps < 2 || sps > MAX_SPS || max_bits <= 0)
		return 0;

	int pad = 4 * sps;
	int lo = act_first > pad ? act_first - pad : 0;
	int hi = act_last + pad < nf ? act_last + pad : nf;

	if (hi - lo < sps) {
		lo = 0;
		hi = nf;
	}

	const float bias = (float)((double)sps * mean_freq);
	const float p_thr_sym = p_thr * (float)sps * 0.5f;
	float metric[MAX_SPS] = { 0 };
	int nsym[MAX_SPS] = { 0 };
	const int mask = (sps & (sps - 1)) == 0 ? (sps - 1) : 0;

	/* Single O(search_len) sliding-window pass over up to 256 symbols evaluates all `sps` phases. */
	int search_hi = lo + 256 * sps;

	if (search_hi > hi)
		search_hi = hi;
	float win_f = 0.0f, win_p = 0.0f;

	for (int j = 0; j < sps; j++) {
		win_f += freq[lo + j];
		win_p += pwr[lo + j];
	}
	int phase = 0;

	for (int start = lo; start + sps <= search_hi; start++) {
		if (win_p >= p_thr_sym) {
			metric[phase] += fabsf(win_f - bias);
			nsym[phase]++;
		}
		if (mask)
			phase = (phase + 1) & mask;
		else if (++phase == sps)
			phase = 0;
		if (start + sps < search_hi) {
			win_f += freq[start + sps] - freq[start];
			win_p += pwr[start + sps] - pwr[start];
		}
	}

	int best_phase = 0;
	float best_metric = -1.0f;

	for (int p = 0; p < sps; p++) {
		if (nsym[p] > 0) {
			float m = metric[p] / (float)nsym[p];

			if (m > best_metric) {
				best_metric = m;
				best_phase = p;
			}
		}
	}

	int s0 = lo + best_phase;
	int nbits = 0;
	float pos = (float)s0;
	const float fsps = (float)sps;
	const float fhi = (float)hi;
	float prev_sym = 0.0f;
	int have_prev = 0;
	const float mf = (float)mean_freq;

	if (start_sample_out)
		*start_sample_out = s0;
	/* Slice [s0, hi) with Gardner zero-crossing timing recovery so continuous multi-packet
	 * bursts stay locked across crystal ppm drift and non-integer inter-packet turnarounds. */
	if (sps == 4) {
		while (pos + 4.0f <= fhi && nbits < max_bits) {
			int i = (int)pos;
			float f = pos - (float)i;
			float f1 = freq[i + 1], f2 = freq[i + 2], f3 = freq[i + 3];
			float sym = 0.5f * ((f1 + f2) + f * (f3 - f1)) - mf;

			bits[nbits++] = sym > 0.0f ? 1u : 0u;
			if (have_prev && i > 0) {
				int mi = f >= 0.5f ? i : i - 1;

				if (pwr[mi] >= p_thr) {
					float y_mid = (f >= 0.5f)
							      ? (freq[i] + (f - 0.5f) * (f1 - freq[i]) - mf)
							      : (freq[i - 1] + (f + 0.5f) * (freq[i] - freq[i - 1]) - mf);

					if (fabsf(y_mid) <= 0.65f && fabsf(sym) <= 0.65f) {
						if ((sym > 0.0f) != (prev_sym > 0.0f)) {
							float denom = fabsf(sym - prev_sym) + 0.15f;
							float err = y_mid / denom;

							if (sym > prev_sym)
								err = -err;
							if (err > 0.5f)
								err = 0.5f;
							else if (err < -0.5f)
								err = -0.5f;
							pos += 0.24f * err;
						} else if (nbits < 32 &&
							   fabsf(sym) < 0.20f * fabsf(y_mid) &&
							   fabsf(prev_sym) < 0.20f * fabsf(y_mid)) {
							pos += 1.0f;
						}
					}
				}
			}
			prev_sym = sym;
			have_prev = 1;
			pos += 4.0f;
		}
		return nbits;
	}
	while (pos + fsps <= fhi && nbits < max_bits) {
		float sym;

		if (sps == 8) {
			int i0 = (int)(pos + 0.5f);

			if (i0 < 0)
				i0 = 0;
			if (i0 + 8 > nf)
				break;
			sym = 0.25f * (freq[i0 + 2] + freq[i0 + 3] + freq[i0 + 4] + freq[i0 + 5]) - mf;
		} else {
			int i0 = (int)(pos + 0.5f);
			float d = 0.0f;

			if (i0 < 0)
				i0 = 0;
			if (i0 + sps > nf)
				break;
			int j0 = sps >> 2;
			int j1 = sps - j0;

			for (int j = j0; j < j1; j++)
				d += freq[i0 + j];
			sym = d / (float)(j1 - j0) - mf;
		}
		bits[nbits++] = sym > 0.0f ? 1u : 0u;

		if (have_prev) {
			float mid = pos - 0.5f;
			int mi = (int)(mid + 0.5f);

			if (mi >= 0 && mi < nf && pwr[mi] >= p_thr) {
				float y_mid = interp_f(freq, nf, mid) - mf;

				if ((sym > 0.0f) != (prev_sym > 0.0f)) {
					float denom = fabsf(sym - prev_sym) + 0.15f;
					float err = y_mid / denom;

					if (sym > prev_sym)
						err = -err;
					if (err > 0.5f)
						err = 0.5f;
					else if (err < -0.5f)
						err = -0.5f;
					pos += 0.16f * fsps * err;
				} else if (fabsf(sym) < 0.20f * fabsf(y_mid) && fabsf(prev_sym) < 0.20f * fabsf(y_mid)) {
					/* Escape exact ±0.5-bit zero-crossing equilibrium on preamble transitions. */
					pos += 0.25f * fsps;
				}
			}
		}
		prev_sym = sym;
		have_prev = 1;
		pos += fsps;
	}
	return nbits;
}

int esb_demod_into(const cf *iq, int nsamp, int sps, float *freq, float *pwr,
		   uint8_t *bits, int max_bits, double *mean_freq, float *mean_pwr)
{
	double mw = 0.0;
	float mp = 0.0f, p_thr = 0.0f;
	int af = 0, al = 0;
	int nf = esb_demod_prep(iq, nsamp, freq, pwr, &mw, &mp, &p_thr, &af, &al);

	if (mean_freq)
		*mean_freq = mw;
	if (mean_pwr)
		*mean_pwr = mp;
	if (nf < sps)
		return 0;
	return esb_demod_slice(freq, pwr, nf, af, al, sps, mw, p_thr, bits, max_bits, NULL);
}
