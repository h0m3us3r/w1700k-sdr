// SPDX-License-Identifier: MIT
/* The search for a preamble in a channel stream (wifi.h), and the receiver it hands over to.
 *
 * Two things are looked for at once, in blocks of sixteen microseconds:
 *
 *   OFDM   the short training field repeats every 16 samples: the lag-16 autocorrelation over
 *          48 samples stays near the power for a hundred samples. Its twelve tones leave it
 *          next to no autocorrelation at lags 4, 8 and 12 (an echo that late gives it some at
 *          one of them); a carrier, a Bluetooth hop or anything else narrow enough to repeat
 *          at lag 16 repeats at all three, and is passed over there. Whether what follows is
 *          a long training field is the OFDM receiver's to say.
 *   DSSS   SYNC is one Barker word after another, a microsecond (20 samples) each: the stream
 *          against the word gives a peak at the same place in every 20 samples, and the share
 *          of the block's energy in those peaks says how much of it is DSSS.
 */
#include <math.h>
#include <stdlib.h>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "wifi.h"

#define BLOCK 320		/* samples: sixteen Barker symbols */
#define LAG 16
#define SPAN 48
#define PLATEAU 40		/* samples the autocorrelation must hold */
#define STF_RATIO 0.3f		/* |autocorrelation|^2 over power^2: 0.55 in amplitude */
#define NARROW_RATIO 0.2f	/* the same at lags 4, 8 and 12: above it at all three, it is narrow */
#define DSSS_SHARE 0.25f	/* of the block's energy in the peaks (noise: 0.05) */
#define DSSS_PEAK 3.0f		/* the best place against the mean of all twenty */

struct wifi_rx {
	struct ofdm *ofdm;
	struct dsss *dsss;
};

struct wifi_rx *wifi_rx_new(void)
{
	struct wifi_rx *rx = calloc(1, sizeof(*rx));

	if (!rx)
		return NULL;
	rx->ofdm = ofdm_new();
	rx->dsss = dsss_new();
	if (!rx->ofdm || !rx->dsss) {
		wifi_rx_free(rx);
		return NULL;
	}
	return rx;
}

void wifi_rx_free(struct wifi_rx *rx)
{
	if (rx) {
		ofdm_free(rx->ofdm);
		dsss_free(rx->dsss);
		free(rx);
	}
}

int64_t wifi_receive(struct wifi_rx *rx, struct cstream *s, int64_t from, const struct wifi_cfg *cfg,
		     wifi_ppdu_fn fn, void *ctx)
{
	int64_t pos = from;
	int run = 0;

	for (;;) {
		const cf *x = s->search_end && pos >= s->search_end ? NULL : cs_window(s, pos, BLOCK + SPAN + LAG + 4);
		float pr[BLOCK + SPAN], pi[BLOCK + SPAN], pw[BLOCK + SPAN];
		float ar = 0.0f, ai = 0.0f, power = 0.0f;
#if defined(__ARM_NEON)
		float xr[BLOCK + SPAN + LAG], xi[BLOCK + SPAN + LAG];
#endif

		if (!x)
			return -1;
#if defined(__ARM_NEON)
		{
			const float *xf = (const float *)(const void *)x;

			for (int i = 0; i < BLOCK + SPAN + LAG; i += 4) {
				float32x4x2_t v = vld2q_f32(xf + 2 * i);

				vst1q_f32(xr + i, v.val[0]);
				vst1q_f32(xi + i, v.val[1]);
			}
			for (int i = 0; i < BLOCK + SPAN; i += 4) {
				float32x4_t ar0 = vld1q_f32(xr + i), ai0 = vld1q_f32(xi + i);
				float32x4_t br0 = vld1q_f32(xr + i + LAG), bi0 = vld1q_f32(xi + i + LAG);
				float32x4_t r = vfmaq_f32(vmulq_f32(ar0, br0), ai0, bi0);
				float32x4_t im = vfmsq_f32(vmulq_f32(ai0, br0), ar0, bi0);
				float32x4_t p = vfmaq_f32(vmulq_f32(br0, br0), bi0, bi0);

				vst1q_f32(pr + i, r);
				vst1q_f32(pi + i, im);
				vst1q_f32(pw + i, p);
			}
			float32x4_t var = vdupq_n_f32(0.0f), vai = vdupq_n_f32(0.0f), vpw = vdupq_n_f32(0.0f);

			for (int i = 0; i < SPAN; i += 4) {
				var = vaddq_f32(var, vld1q_f32(pr + i));
				vai = vaddq_f32(vai, vld1q_f32(pi + i));
				vpw = vaddq_f32(vpw, vld1q_f32(pw + i));
			}
			ar = vaddvq_f32(var);
			ai = vaddvq_f32(vai);
			power = vaddvq_f32(vpw);
		}
#else
		for (int i = 0; i < BLOCK + SPAN; i++) {
			float xr = crealf(x[i]), xi = cimagf(x[i]);
			float yr = crealf(x[i + LAG]), yi = cimagf(x[i + LAG]);

			pr[i] = xr * yr + xi * yi;
			pi[i] = xi * yr - xr * yi;
			pw[i] = yr * yr + yi * yi;
		}
		for (int i = 0; i < SPAN; i++) {
			ar += pr[i];
			ai += pi[i];
			power += pw[i];
		}
#endif
		for (int n = 0; n < BLOCK; n++) {
			if (ar * ar + ai * ai > STF_RATIO * power * power && power > 0)
				run++;
			else
				run = 0;
			if (run >= PLATEAU) {
				float r4r, r4i, r8r, r8i, r12r, r12i, under, limit;

#if defined(__ARM_NEON)
				float32x4_t v4r = vdupq_n_f32(0.0f), v4i = vdupq_n_f32(0.0f);
				float32x4_t v8r = vdupq_n_f32(0.0f), v8i = vdupq_n_f32(0.0f);
				float32x4_t v12r = vdupq_n_f32(0.0f), v12i = vdupq_n_f32(0.0f);
				float32x4_t vu = vdupq_n_f32(0.0f);

				for (int i = 0; i < SPAN; i += 4) {
					float32x4_t a0 = vld1q_f32(xr + n + i), b0 = vld1q_f32(xi + n + i);
					float32x4_t a4 = vld1q_f32(xr + n + i + 4), b4 = vld1q_f32(xi + n + i + 4);
					float32x4_t a8 = vld1q_f32(xr + n + i + 8), b8 = vld1q_f32(xi + n + i + 8);
					float32x4_t a12 = vld1q_f32(xr + n + i + 12), b12 = vld1q_f32(xi + n + i + 12);

					v4r = vfmaq_f32(vfmaq_f32(v4r, a0, a4), b0, b4);
					v4i = vfmsq_f32(vfmaq_f32(v4i, b0, a4), a0, b4);
					v8r = vfmaq_f32(vfmaq_f32(v8r, a0, a8), b0, b8);
					v8i = vfmsq_f32(vfmaq_f32(v8i, b0, a8), a0, b8);
					v12r = vfmaq_f32(vfmaq_f32(v12r, a0, a12), b0, b12);
					v12i = vfmsq_f32(vfmaq_f32(v12i, b0, a12), a0, b12);
					vu = vfmaq_f32(vfmaq_f32(vu, a0, a0), b0, b0);
				}
				r4r = vaddvq_f32(v4r); r4i = vaddvq_f32(v4i);
				r8r = vaddvq_f32(v8r); r8i = vaddvq_f32(v8i);
				r12r = vaddvq_f32(v12r); r12i = vaddvq_f32(v12i);
				under = vaddvq_f32(vu);
#else
				cf r4 = 0, r8 = 0, r12 = 0;

				under = 0;
				for (int i = 0; i < SPAN; i++) {
					r4 += x[n + i] * conjf(x[n + i + 4]);
					r8 += x[n + i] * conjf(x[n + i + 8]);
					r12 += x[n + i] * conjf(x[n + i + 12]);
					under += crealf(x[n + i] * conjf(x[n + i]));
				}
				r4r = crealf(r4); r4i = cimagf(r4);
				r8r = crealf(r8); r8i = cimagf(r8);
				r12r = crealf(r12); r12i = cimagf(r12);
#endif
				limit = NARROW_RATIO * under * under;
				if (r4r * r4r + r4i * r4i <= limit || r8r * r8r + r8i * r8i <= limit ||
				    r12r * r12r + r12i * r12i <= limit)
					return ofdm_receive(rx->ofdm, s, pos + n - run + 1, ar + I * ai, cfg, fn, ctx);
				run = 0;	/* narrow: looked at again once it has held as long anew */
			}
			ar += pr[n + SPAN] - pr[n];
			ai += pi[n + SPAN] - pi[n];
			power += pw[n + SPAN] - pw[n];
		}
		if (!run) {
			/* The Barker word at 20 Msps is six runs of one sign, at samples 0, 2, 4, 8, 10, 15
			 * to 20: against the running sum of the stream it is seven terms. */
			float sr[BLOCK + 21], si[BLOCK + 21];
			float energy[20] = { 0 }, total = 0, mean = 0;
			int best = 0;

			sr[0] = 0.0f;
			si[0] = 0.0f;
#if defined(__ARM_NEON)
			{
				const float32x4_t zero = vdupq_n_f32(0.0f);
				float cr = 0.0f, ci = 0.0f;

				for (int n = 0; n < BLOCK + 20; n += 4) {
					float32x4_t vr = vld1q_f32(xr + n), vi = vld1q_f32(xi + n);
					float32x4_t tr = vaddq_f32(vr, vextq_f32(zero, vr, 3));
					float32x4_t ti = vaddq_f32(vi, vextq_f32(zero, vi, 3));
					float32x4_t pr4 = vaddq_f32(vaddq_f32(tr, vextq_f32(zero, tr, 2)), vdupq_n_f32(cr));
					float32x4_t pi4 = vaddq_f32(vaddq_f32(ti, vextq_f32(zero, ti, 2)), vdupq_n_f32(ci));

					vst1q_f32(sr + n + 1, pr4);
					vst1q_f32(si + n + 1, pi4);
					cr = vgetq_lane_f32(pr4, 3);
					ci = vgetq_lane_f32(pi4, 3);
				}
				float32x4_t vtot = vdupq_n_f32(0.0f);
				float32x4_t ven[5] = { vdupq_n_f32(0.0f), vdupq_n_f32(0.0f), vdupq_n_f32(0.0f),
						       vdupq_n_f32(0.0f), vdupq_n_f32(0.0f) };

				for (int n = 0; n < BLOCK; n += 20) {
					for (int g = 0; g < 5; g++) {
						const int k = n + 4 * g;
						float32x4_t tr = vaddq_f32(
							vsubq_f32(vld1q_f32(sr + k + 2), vld1q_f32(sr + k + 4)),
							vaddq_f32(vsubq_f32(vld1q_f32(sr + k + 8), vld1q_f32(sr + k + 10)),
								  vld1q_f32(sr + k + 15)));
						float32x4_t ti = vaddq_f32(
							vsubq_f32(vld1q_f32(si + k + 2), vld1q_f32(si + k + 4)),
							vaddq_f32(vsubq_f32(vld1q_f32(si + k + 8), vld1q_f32(si + k + 10)),
								  vld1q_f32(si + k + 15)));
						float32x4_t yr = vsubq_f32(vaddq_f32(tr, tr),
									   vaddq_f32(vld1q_f32(sr + k), vld1q_f32(sr + k + 20)));
						float32x4_t yi = vsubq_f32(vaddq_f32(ti, ti),
									   vaddq_f32(vld1q_f32(si + k), vld1q_f32(si + k + 20)));
						float32x4_t xvr = vld1q_f32(xr + k), xvi = vld1q_f32(xi + k);

						ven[g] = vfmaq_f32(vfmaq_f32(ven[g], yr, yr), yi, yi);
						vtot = vfmaq_f32(vfmaq_f32(vtot, xvr, xvr), xvi, xvi);
					}
				}
				for (int g = 0; g < 5; g++)
					vst1q_f32(energy + 4 * g, ven[g]);
				total = vaddvq_f32(vtot);
			}
#else
			for (int n = 0; n < BLOCK + 20; n++) {
				sr[n + 1] = sr[n] + crealf(x[n]);
				si[n + 1] = si[n] + cimagf(x[n]);
			}
			for (int n = 0, mod20 = 0; n < BLOCK; n++) {
				float yr = 2.0f * (sr[n + 2] - sr[n + 4] + sr[n + 8] - sr[n + 10] + sr[n + 15]) -
					   sr[n] - sr[n + 20];
				float yi = 2.0f * (si[n + 2] - si[n + 4] + si[n + 8] - si[n + 10] + si[n + 15]) -
					   si[n] - si[n + 20];
				float xr = crealf(x[n]), xi = cimagf(x[n]);

				energy[mod20] += yr * yr + yi * yi;
				total += xr * xr + xi * xi;
				if (++mod20 == 20)
					mod20 = 0;
			}
#endif
			for (int i = 0; i < 20; i++) {
				mean += energy[i] * 0.05f;
				if (energy[i] > energy[best])
					best = i;
			}
			if (total > 0 && energy[best] > DSSS_SHARE * 20 * total && energy[best] > DSSS_PEAK * mean) {
				float before = sqrtf(energy[(best + 19) % 20]), at = sqrtf(energy[best]);
				float after = sqrtf(energy[(best + 1) % 20]), bend = before - 2 * at + after;
				double frac = bend < 0 ? 0.5 * (double)(before - after) / (double)bend : 0;

				return dsss_receive(rx->dsss, s,
						    (double)(pos + best) + (frac > 0.5 ? 0.5 : frac < -0.5 ? -0.5 : frac),
						    cfg, fn, ctx);
			}
		}
		pos += BLOCK;
		cs_release(s, pos - 4 * BLOCK);
	}
}
