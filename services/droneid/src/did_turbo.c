// SPDX-License-Identifier: MIT
/* 3GPP TS 36.212 LTE Turbo Encoder / Rate Matcher & Max-Log-MAP Decoder for DJI DroneID.
 *
 * Parameters (3GPP TS 36.212 §5.1.3.2 & §5.1.4.1):
 *   - Block length K = 1408 bits (176 bytes), QPP interleaver f1 = 43, f2 = 88
 *   - 8-state RSC constituent code: feedback g0 = 013 (1 + D^2 + D^3), feedforward g1 = 015 (1 + D + D^3)
 *   - Sub-block interleaver: C = 32 columns, R = 45 rows (K_PI = 1440, N_D = 28 dummy bits for D = 1412)
 *   - Circular buffer: K_w = 3 * 1440 = 4320, output rate-matched length E = 7200 coded bits
 *
 * Optimizations:
 *   - One-time precomputed rate-match table (7200 entries) & QPP interleaver LUT (1408 entries).
 *   - Branchless 8-state Max-Log-MAP BCJR SISO vectorized across two 4-lane ARM64 NEON vectors.
 */
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "droneid.h"

#define SUB_C 32
#define SUB_R 45			/* ceil(1412 / 32) = 45 */
#define SUB_KPI (SUB_C * SUB_R)		/* 1440 */
#define SUB_ND (SUB_KPI - DID_TURBO_D)	/* 28 dummy bits */
#define CIRC_KW (3 * SUB_KPI)		/* 4320 */
#define INF_NEG (-1e20f)
#define EXT_SCALE 0.75f

static const int col_perm[SUB_C] = {
	0, 16, 8, 24, 4, 20, 12, 28, 2, 18, 10, 26, 6, 22, 14, 30,
	1, 17, 9, 25, 5, 21, 13, 29, 3, 19, 11, 27, 7, 23, 15, 31,
};

struct rsc_step {
	uint8_t next_state;
	uint8_t parity;
};

static inline struct rsc_step rsc_trans(int state, int bit)
{
	int s0 = state & 1;
	int s1 = (state >> 1) & 1;
	int s2 = (state >> 2) & 1;
	int fb = (bit ^ s1 ^ s2) & 1;
	int par = (fb ^ s0 ^ s2) & 1;
	int next = ((s1 << 2) | (s0 << 1) | fb) & 7;

	return (struct rsc_step){ .next_state = (uint8_t)next, .parity = (uint8_t)par };
}

static inline int subblock_src(int k, int shift1)
{
	int col = k / SUB_R;
	int row = k % SUB_R;
	int idx = shift1 ? ((col_perm[col] + SUB_C * row + 1) % SUB_KPI)
			 : (row * SUB_C + col_perm[col]);

	return idx >= SUB_ND ? (idx - SUB_ND) : -1;
}

static inline int circ_map(int pos, int *stream_out)
{
	if (pos < SUB_KPI) {
		*stream_out = 0;
		return subblock_src(pos, 0);
	}
	int rem = pos - SUB_KPI;
	int k = rem >> 1;

	if ((rem & 1) == 0) {
		*stream_out = 1;
		return subblock_src(k, 0);
	}
	*stream_out = 2;
	return subblock_src(k, 1);
}

/* One-time thread-safe LUT initialization (rate-matching map + QPP permutation). */
static pthread_once_t lut_once = PTHREAD_ONCE_INIT;
static uint8_t rate_stream[DID_CODED_BITS];
static uint16_t rate_idx[DID_CODED_BITS];
static uint16_t qpp_tab[DID_TURBO_K];

static void init_luts(void)
{
	for (int i = 0; i < DID_TURBO_K; i++) {
		int64_t x = (int64_t)DID_TURBO_F1 * i + (int64_t)DID_TURBO_F2 * i * i;

		qpp_tab[i] = (uint16_t)(x % DID_TURBO_K);
	}
	/* 3GPP TS 36.212 §5.1.4.1.2 circular-buffer start for Redundancy Version 0:
	 *   k0 = R_subblock * (2 * ceil(K_w / (8 * R_subblock)) * rv_idx + 2) = 2 * 45 = 90.
	 * Skips columns 0 & 1 of v0 (88 valid non-NULL bits), placing the wrapped contiguous
	 * systematic stream at transmitted bit offset 4236 - 88 = 4148. */
	int pos = 2 * SUB_R;

	for (int i = 0; i < DID_CODED_BITS; i++) {
		int stream = 0, idx = -1;

		while ((idx = circ_map(pos, &stream)) < 0) {
			if (++pos >= CIRC_KW)
				pos = 0;
		}
		rate_stream[i] = (uint8_t)stream;
		rate_idx[i] = (uint16_t)idx;
		if (++pos >= CIRC_KW)
			pos = 0;
	}
}

/* ---- 3GPP LTE Turbo Encoder + Rate Matcher (E = 7200, RV = 0) --------------------------------- */

void did_turbo_encode(const uint8_t *info_bytes, uint8_t *coded_bits_7200)
{
	uint8_t u[DID_TURBO_K];
	uint8_t d0[DID_TURBO_D], d1[DID_TURBO_D], d2[DID_TURBO_D];

	pthread_once(&lut_once, init_luts);
	for (int i = 0; i < DID_TURBO_K; i++)
		u[i] = (uint8_t)((info_bytes[i >> 3] >> (7 - (i & 7))) & 1u);

	/* Constituent encoder 1 (natural order). */
	int s1 = 0;

	for (int i = 0; i < DID_TURBO_K; i++) {
		struct rsc_step st = rsc_trans(s1, u[i]);

		d0[i] = u[i];
		d1[i] = st.parity;
		s1 = st.next_state;
	}
	/* Constituent encoder 2 (QPP interleaved order). */
	int s2 = 0;

	for (int i = 0; i < DID_TURBO_K; i++) {
		uint8_t ui = u[qpp_tab[i]];
		struct rsc_step st = rsc_trans(s2, ui);

		d2[i] = st.parity;
		s2 = st.next_state;
	}

	/* Trellis termination (3GPP TS 36.212 §5.1.3.2.2): 3 tail steps per encoder -> 12 bits. */
	uint8_t x1[3], z1[3], x2[3], z2[3];

	for (int t = 0; t < 3; t++) {
		int fb1 = (((s1 >> 1) ^ (s1 >> 2)) & 1);
		struct rsc_step st1 = rsc_trans(s1, fb1);

		x1[t] = (uint8_t)fb1;
		z1[t] = st1.parity;
		s1 = st1.next_state;

		int fb2 = (((s2 >> 1) ^ (s2 >> 2)) & 1);
		struct rsc_step st2 = rsc_trans(s2, fb2);

		x2[t] = (uint8_t)fb2;
		z2[t] = st2.parity;
		s2 = st2.next_state;
	}
	d0[DID_TURBO_K + 0] = x1[0]; d1[DID_TURBO_K + 0] = z1[0]; d2[DID_TURBO_K + 0] = x1[1];
	d0[DID_TURBO_K + 1] = z1[1]; d1[DID_TURBO_K + 1] = x1[2]; d2[DID_TURBO_K + 1] = z1[2];
	d0[DID_TURBO_K + 2] = x2[0]; d1[DID_TURBO_K + 2] = z2[0]; d2[DID_TURBO_K + 2] = x2[1];
	d0[DID_TURBO_K + 3] = z2[1]; d1[DID_TURBO_K + 3] = x2[2]; d2[DID_TURBO_K + 3] = z2[2];

	/* Rate matching bit selection using precomputed circular buffer LUT. */
	for (int i = 0; i < DID_CODED_BITS; i++) {
		uint8_t st = rate_stream[i];
		uint16_t idx = rate_idx[i];

		coded_bits_7200[i] = st == 0 ? d0[idx] : st == 1 ? d1[idx] : d2[idx];
	}
}

/* ---- Max-Log-MAP BCJR SISO Decoder (8-state RSC, branchless 8-wide NEON) ---------------------- */

struct did_turbo_ws {
	float r0[DID_TURBO_D], r1[DID_TURBO_D], r2[DID_TURBO_D];
	float sys2[DID_TURBO_K], pri1[DID_TURBO_K], pri2[DID_TURBO_K];
	float ext1[DID_TURBO_K], ext2[DID_TURBO_K], post1[DID_TURBO_K], post2[DID_TURBO_K];
	float alpha[DID_TURBO_K + 4][8];
};

struct did_turbo_ws *did_turbo_ws_new(void)
{
	pthread_once(&lut_once, init_luts);
	return calloc(1, sizeof(struct did_turbo_ws));
}

void did_turbo_ws_free(struct did_turbo_ws *ws)
{
	free(ws);
}

#if !defined(__ARM_NEON)
static inline float max2(float a, float b)
{
	return a > b ? a : b;
}
#endif

static void bcjr_siso(float alpha[DID_TURBO_K + 4][8],
		      const float *restrict sys_llr, const float *restrict par_llr,
		      const float *restrict pri_llr,
		      const float tail_sys[3], const float tail_par[3],
		      float *restrict ext_llr, float *restrict post_llr)
{
	alpha[0][0] = 0.0f;
	for (int s = 1; s < 8; s++)
		alpha[0][s] = INF_NEG;

#if defined(__ARM_NEON)
	/* Forward recursion: 2 x float32x4_t covering all 8 states branchlessly. */
	float32x4_t a_lo = vld1q_f32(alpha[0]);
	float32x4_t a_hi = vld1q_f32(alpha[0] + 4);

	for (int t = 0; t < DID_TURBO_K + 3; t++) {
		float ls = (t < DID_TURBO_K) ? (sys_llr[t] + pri_llr[t]) : tail_sys[t - DID_TURBO_K];
		float lp = (t < DID_TURBO_K) ? par_llr[t] : tail_par[t - DID_TURBO_K];
		float g_pp = 0.5f * (ls + lp);
		float g_pm = 0.5f * (ls - lp);
		float a[8];

		vst1q_f32(a, a_lo);
		vst1q_f32(a + 4, a_hi);
		/* Predecessor vectors for next states [0,1,2,3] and [4,5,6,7]. */
		float p0_lo_a[4] = { a[0], a[4], a[1], a[5] };
		float p1_lo_a[4] = { a[4], a[0], a[5], a[1] };
		float p0_hi_a[4] = { a[6], a[2], a[7], a[3] };
		float p1_hi_a[4] = { a[2], a[6], a[3], a[7] };
		float g_lo_a[4] = { g_pp, g_pp, g_pm, g_pm };
		float g_hi_a[4] = { g_pm, g_pm, g_pp, g_pp };
		float32x4_t g_lo = vld1q_f32(g_lo_a);
		float32x4_t g_hi = vld1q_f32(g_hi_a);
		float32x4_t n_lo = vmaxq_f32(vaddq_f32(vld1q_f32(p0_lo_a), g_lo),
					     vsubq_f32(vld1q_f32(p1_lo_a), g_lo));
		float32x4_t n_hi = vmaxq_f32(vaddq_f32(vld1q_f32(p0_hi_a), g_hi),
					     vsubq_f32(vld1q_f32(p1_hi_a), g_hi));
		float32x4_t v_max = vdupq_n_f32(vmaxvq_f32(vmaxq_f32(n_lo, n_hi)));

		a_lo = vsubq_f32(n_lo, v_max);
		a_hi = vsubq_f32(n_hi, v_max);
		vst1q_f32(alpha[t + 1], a_lo);
		vst1q_f32(alpha[t + 1] + 4, a_hi);
	}

	/* Backward recursion from terminated state 0 at t = K+3. */
	float b_init[8] = { 0.0f, INF_NEG, INF_NEG, INF_NEG, INF_NEG, INF_NEG, INF_NEG, INF_NEG };
	float32x4_t b_lo = vld1q_f32(b_init);
	float32x4_t b_hi = vld1q_f32(b_init + 4);

	for (int t = DID_TURBO_K + 2; t >= 0; t--) {
		float ls = (t < DID_TURBO_K) ? (sys_llr[t] + pri_llr[t]) : tail_sys[t - DID_TURBO_K];
		float lp = (t < DID_TURBO_K) ? par_llr[t] : tail_par[t - DID_TURBO_K];
		float g_pp = 0.5f * (ls + lp);
		float g_pm = 0.5f * (ls - lp);
		float b[8];

		vst1q_f32(b, b_lo);
		vst1q_f32(b + 4, b_hi);
		/* Next-state beta vectors for s = [0,1,2,3] and [4,5,6,7]. */
		float s0_lo_a[4] = { b[0], b[2], b[5], b[7] };
		float s1_lo_a[4] = { b[1], b[3], b[4], b[6] };
		float g_a[4] = { g_pp, g_pm, g_pm, g_pp };
		float32x4_t vg = vld1q_f32(g_a);
		float32x4_t vs0 = vld1q_f32(s0_lo_a);
		float32x4_t vs1 = vld1q_f32(s1_lo_a);
		float32x4_t b0_lo = vaddq_f32(vs0, vg);
		float32x4_t b1_lo = vsubq_f32(vs1, vg);
		float32x4_t b0_hi = vaddq_f32(vs1, vg);
		float32x4_t b1_hi = vsubq_f32(vs0, vg);
		float32x4_t nb_lo = vmaxq_f32(b0_lo, b1_lo);
		float32x4_t nb_hi = vmaxq_f32(b0_hi, b1_hi);

		if (t < DID_TURBO_K) {
			float32x4_t al = vld1q_f32(alpha[t]);
			float32x4_t ah = vld1q_f32(alpha[t] + 4);
			float l0 = vmaxvq_f32(vmaxq_f32(vaddq_f32(al, b0_lo), vaddq_f32(ah, b0_hi)));
			float l1 = vmaxvq_f32(vmaxq_f32(vaddq_f32(al, b1_lo), vaddq_f32(ah, b1_hi)));
			float app = l0 - l1;

			post_llr[t] = app;
			ext_llr[t] = (app - sys_llr[t] - pri_llr[t]) * EXT_SCALE;
		}
		float32x4_t v_bmax = vdupq_n_f32(vmaxvq_f32(vmaxq_f32(nb_lo, nb_hi)));

		b_lo = vsubq_f32(nb_lo, v_bmax);
		b_hi = vsubq_f32(nb_hi, v_bmax);
	}
#else
	/* Unrolled branchless 8-state forward recursion (auto-vectorizable on x86_64). */
	for (int t = 0; t < DID_TURBO_K + 3; t++) {
		float ls = (t < DID_TURBO_K) ? (sys_llr[t] + pri_llr[t]) : tail_sys[t - DID_TURBO_K];
		float lp = (t < DID_TURBO_K) ? par_llr[t] : tail_par[t - DID_TURBO_K];
		float g_pp = 0.5f * (ls + lp);
		float g_pm = 0.5f * (ls - lp);
		const float *a = alpha[t];
		float n[8];

		n[0] = max2(a[0] + g_pp, a[4] - g_pp);
		n[1] = max2(a[4] + g_pp, a[0] - g_pp);
		n[2] = max2(a[1] + g_pm, a[5] - g_pm);
		n[3] = max2(a[5] + g_pm, a[1] - g_pm);
		n[4] = max2(a[6] + g_pm, a[2] - g_pm);
		n[5] = max2(a[2] + g_pm, a[6] - g_pm);
		n[6] = max2(a[7] + g_pp, a[3] - g_pp);
		n[7] = max2(a[3] + g_pp, a[7] - g_pp);
		float m_max = max2(max2(max2(n[0], n[1]), max2(n[2], n[3])),
				   max2(max2(n[4], n[5]), max2(n[6], n[7])));

		for (int s = 0; s < 8; s++)
			alpha[t + 1][s] = n[s] - m_max;
	}

	float b[8] = { 0.0f, INF_NEG, INF_NEG, INF_NEG, INF_NEG, INF_NEG, INF_NEG, INF_NEG };

	for (int t = DID_TURBO_K + 2; t >= 0; t--) {
		float ls = (t < DID_TURBO_K) ? (sys_llr[t] + pri_llr[t]) : tail_sys[t - DID_TURBO_K];
		float lp = (t < DID_TURBO_K) ? par_llr[t] : tail_par[t - DID_TURBO_K];
		float g_pp = 0.5f * (ls + lp);
		float g_pm = 0.5f * (ls - lp);
		float b0[8], b1[8], nb[8];

		b0[0] = b[0] + g_pp; b1[0] = b[1] - g_pp;
		b0[1] = b[2] + g_pm; b1[1] = b[3] - g_pm;
		b0[2] = b[5] + g_pm; b1[2] = b[4] - g_pm;
		b0[3] = b[7] + g_pp; b1[3] = b[6] - g_pp;
		b0[4] = b[1] + g_pp; b1[4] = b[0] - g_pp;
		b0[5] = b[3] + g_pm; b1[5] = b[2] - g_pm;
		b0[6] = b[4] + g_pm; b1[6] = b[5] - g_pm;
		b0[7] = b[6] + g_pp; b1[7] = b[7] - g_pp;

		for (int s = 0; s < 8; s++)
			nb[s] = max2(b0[s], b1[s]);

		if (t < DID_TURBO_K) {
			const float *a = alpha[t];
			float l0 = max2(max2(max2(a[0] + b0[0], a[1] + b0[1]), max2(a[2] + b0[2], a[3] + b0[3])),
					max2(max2(a[4] + b0[4], a[5] + b0[5]), max2(a[6] + b0[6], a[7] + b0[7])));
			float l1 = max2(max2(max2(a[0] + b1[0], a[1] + b1[1]), max2(a[2] + b1[2], a[3] + b1[3])),
					max2(max2(a[4] + b1[4], a[5] + b1[5]), max2(a[6] + b1[6], a[7] + b1[7])));
			float app = l0 - l1;

			post_llr[t] = app;
			ext_llr[t] = (app - sys_llr[t] - pri_llr[t]) * EXT_SCALE;
		}
		float b_max = max2(max2(max2(nb[0], nb[1]), max2(nb[2], nb[3])),
				   max2(max2(nb[4], nb[5]), max2(nb[6], nb[7])));

		for (int s = 0; s < 8; s++)
			b[s] = nb[s] - b_max;
	}
#endif
}

/* 3GPP TS 36.212 §5.1.1 CRC-24A (poly 0x1864CFB, MSB-first, init 0).
 * Real DJI OcuSync 2.0 176-byte transport blocks carry CRC-24A in bytes 173..175
 * so did_crc24a(bytes, 176) == 0 on valid over-the-air frames. */
uint32_t did_crc24a(const uint8_t *data, size_t len)
{
	uint32_t crc = 0;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)data[i] << 16;
		for (int b = 0; b < 8; b++)
			crc = (crc & 0x800000u) ? (((crc << 1) ^ 0x864CFBu) & 0xFFFFFFu)
						: ((crc << 1) & 0xFFFFFFu);
	}
	return crc;
}

static int check_and_extract_duml(const float *llr, uint8_t out_91[DID_PAYLOAD_BYTES], int *crc24a_ok)
{
	uint8_t bytes[DID_TURBO_K / 8];

	memset(bytes, 0, sizeof(bytes));
	for (int i = 0; i < DID_TURBO_K; i++) {
		if (llr[i] < 0.0f)
			bytes[i >> 3] |= (uint8_t)(1u << (7 - (i & 7)));
	}
	uint16_t want = did_crc16(bytes, DID_PAYLOAD_BYTES - 2);
	uint16_t got = (uint16_t)((uint16_t)bytes[DID_PAYLOAD_BYTES - 2] |
				  ((uint16_t)bytes[DID_PAYLOAD_BYTES - 1] << 8));

	if (want != got)
		return 0;
	if (crc24a_ok)
		*crc24a_ok = (did_crc24a(bytes, sizeof(bytes)) == 0);
	memcpy(out_91, bytes, DID_PAYLOAD_BYTES);
	return 1;
}

int did_turbo_decode_ex(struct did_turbo_ws *ws, const float *llr_7200, int max_iters,
			uint8_t out_91[DID_PAYLOAD_BYTES], int *used_turbo, int *iters_done,
			int *crc24a_ok)
{
	if (!ws) {
		struct did_turbo_ws *tmp = did_turbo_ws_new();

		if (!tmp)
			return 0;
		int ok = did_turbo_decode_ex(tmp, llr_7200, max_iters, out_91, used_turbo, iters_done, crc24a_ok);

		did_turbo_ws_free(tmp);
		return ok;
	}

	pthread_once(&lut_once, init_luts);
	float *r0 = ws->r0, *r1 = ws->r1, *r2 = ws->r2;

	memset(r0, 0, sizeof(ws->r0));
	memset(r1, 0, sizeof(ws->r1));
	memset(r2, 0, sizeof(ws->r2));

	/* 1. Soft rate recovery via precomputed LUT: chase-combine all 7,200 descrambled LLRs. */
	float *streams[3] = { r0, r1, r2 };

	for (int i = 0; i < DID_CODED_BITS; i++)
		streams[rate_stream[i]][rate_idx[i]] += llr_7200[i];

	/* 2. Fast path: hard decision directly on combined systematic bits (zero Turbo cost!). */
	if (check_and_extract_duml(r0, out_91, crc24a_ok)) {
		if (used_turbo)
			*used_turbo = 0;
		if (iters_done)
			*iters_done = 0;
		return 1;
	}

	if (max_iters <= 0)
		return 0;

	/* 3. Fallback: full Max-Log-MAP LTE Turbo decoder (heap workspace, zero large stack arrays). */
	float *sys2 = ws->sys2, *pri1 = ws->pri1, *pri2 = ws->pri2;
	float *ext1 = ws->ext1, *ext2 = ws->ext2, *post1 = ws->post1, *post2 = ws->post2;
	float tail_s1[3] = { r0[DID_TURBO_K + 0], r2[DID_TURBO_K + 0], r1[DID_TURBO_K + 1] };
	float tail_p1[3] = { r1[DID_TURBO_K + 0], r0[DID_TURBO_K + 1], r2[DID_TURBO_K + 1] };
	float tail_s2[3] = { r0[DID_TURBO_K + 2], r2[DID_TURBO_K + 2], r1[DID_TURBO_K + 3] };
	float tail_p2[3] = { r1[DID_TURBO_K + 2], r0[DID_TURBO_K + 3], r2[DID_TURBO_K + 3] };

	for (int i = 0; i < DID_TURBO_K; i++) {
		sys2[i] = r0[qpp_tab[i]];
		pri1[i] = 0.0f;
	}

	for (int iter = 1; iter <= max_iters; iter++) {
		bcjr_siso(ws->alpha, r0, r1, pri1, tail_s1, tail_p1, ext1, post1);
		for (int i = 0; i < DID_TURBO_K; i++)
			pri2[i] = ext1[qpp_tab[i]];

		bcjr_siso(ws->alpha, sys2, r2, pri2, tail_s2, tail_p2, ext2, post2);
		for (int i = 0; i < DID_TURBO_K; i++) {
			int p = qpp_tab[i];

			pri1[p] = ext2[i];
			post1[p] = post2[i];
		}

		if (check_and_extract_duml(post1, out_91, crc24a_ok)) {
			if (used_turbo)
				*used_turbo = 1;
			if (iters_done)
				*iters_done = iter;
			return 1;
		}
	}
	return 0;
}

int did_turbo_decode_ws(struct did_turbo_ws *ws, const float *llr_7200, int max_iters,
			uint8_t out_91[DID_PAYLOAD_BYTES], int *used_turbo, int *iters_done)
{
	return did_turbo_decode_ex(ws, llr_7200, max_iters, out_91, used_turbo, iters_done, NULL);
}

int did_turbo_decode(const float *llr_7200, int max_iters, uint8_t out_91[DID_PAYLOAD_BYTES],
		     int *used_turbo, int *iters_done)
{
	return did_turbo_decode_ex(NULL, llr_7200, max_iters, out_91, used_turbo, iters_done, NULL);
}
