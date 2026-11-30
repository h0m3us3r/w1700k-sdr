// SPDX-License-Identifier: MIT
/* The decoder of 802.11's convolutional code (viterbi.h).
 *
 * 64 states. The state after input u is ((old << 1) | u) & 63, so states 2j and 2j + 1 are both
 * reached from old states j and j + 32, and a state's last input bit is its bit 0. Both
 * generators have a tap on the newest and on the oldest bit of the register, so within such a
 * butterfly the four branches put out (a, b), (~a, ~b), (~a, ~b), (a, b):
 *
 *   new[2j]     = best(old[j] + m, old[j + 32] - m)
 *   new[2j + 1] = best(old[j] - m, old[j + 32] + m)        m = (a ? x0 : -x0) + (b ? x1 : -x1)
 *
 * with x0, x1 the two soft values of the step (positive: a one) and "best" the larger. Metrics
 * are 16-bit and wrap: two are compared by the sign of their difference, which holds while the
 * spread between the best and the worst state stays under 2^15. It is under 6 steps of the
 * largest branch metric, 6 * 2 * 127.
 *
 * The step is written once, over vectors of eight 16-bit lanes in the compilers' vector
 * extension: NEON on the unit, SSE2 on a development host, the same lines. VITERBI_SCALAR
 * builds the plain loop instead, which the tests hold the vector step to.
 */
#include <stdlib.h>
#include <string.h>

#include "viterbi.h"

#define STATES 64

struct viterbi {
	uint64_t *decisions;	/* per step: bit s = the survivor into state s came from j + 32 */
	int steps;
};

/* Output pair (a, b) of the branch from state j (bit 5 the oldest input) with input 0. */
static void branch_of(unsigned int j, int *a, int *b)
{
	unsigned int u1 = j & 1, u2 = (j >> 1) & 1, u3 = (j >> 2) & 1, u5 = (j >> 4) & 1, u6 = (j >> 5) & 1;

	*a = (int)(u2 ^ u3 ^ u5 ^ u6);		/* g0 = 133: u, u-2, u-3, u-5, u-6 */
	*b = (int)(u1 ^ u2 ^ u3 ^ u6);		/* g1 = 171: u, u-1, u-2, u-3, u-6 */
}

void viterbi_encode(const uint8_t *bits, int nbits, uint8_t *coded)
{
	unsigned int state = 0;

	for (int i = 0; i < nbits; i++) {
		int a, b;

		branch_of(state, &a, &b);
		coded[2 * i] = (uint8_t)(a ^ (bits[i] & 1));
		coded[2 * i + 1] = (uint8_t)(b ^ (bits[i] & 1));
		state = ((state << 1) | (bits[i] & 1u)) & 63u;
	}
}

struct viterbi *viterbi_new(int max_bits)
{
	struct viterbi *v;

	if (max_bits <= 0)
		return NULL;
	v = calloc(1, sizeof(*v));
	if (!v)
		return NULL;
	v->steps = max_bits;
	v->decisions = malloc((size_t)max_bits * sizeof(*v->decisions));
	if (!v->decisions) {
		free(v);
		return NULL;
	}
	return v;
}

void viterbi_free(struct viterbi *v)
{
	if (v) {
		free(v->decisions);
		free(v);
	}
}

/* Compile-time branch sign tables for j = 0..31 (u6 = 0): +1 where branch output is 1, else -1. */
#define V_SA(j) (((((j) >> 1) ^ ((j) >> 2) ^ ((j) >> 4)) & 1) ? 1 : -1)
#define V_SB(j) ((((j) ^ ((j) >> 1) ^ ((j) >> 2)) & 1) ? 1 : -1)
#define V_ROW8(M, b) { M((b)+0), M((b)+1), M((b)+2), M((b)+3), M((b)+4), M((b)+5), M((b)+6), M((b)+7) }

#if !defined(VITERBI_SCALAR) && defined(__ARM_NEON) && \
	defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#include <arm_neon.h>

static void run(struct viterbi *v, const int8_t *soft, int nbits, uint16_t *metric)
{
	static const int16_t sa_tab[4][8] = { V_ROW8(V_SA, 0), V_ROW8(V_SA, 8), V_ROW8(V_SA, 16), V_ROW8(V_SA, 24) };
	static const int16_t sb_tab[4][8] = { V_ROW8(V_SB, 0), V_ROW8(V_SB, 8), V_ROW8(V_SB, 16), V_ROW8(V_SB, 24) };
	static const uint8_t bit_w[16] = { 1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128 };
	const uint8x16_t weights = vld1q_u8(bit_w);
	int16x8_t sa[4], sb[4];
	uint16x8_t old[8], even[4], odd[4], de[4], dd[4];
	uint8x16_t db[4];

	for (int k = 0; k < 4; k++) {
		sa[k] = vld1q_s16(sa_tab[k]);
		sb[k] = vld1q_s16(sb_tab[k]);
	}
	for (int k = 0; k < 8; k++)
		old[k] = vld1q_u16(metric + 8 * k);
	for (int t = 0; t < nbits; t++) {
		int16x8_t vx0 = vdupq_n_s16(soft[2 * t]);
		int16x8_t vx1 = vdupq_n_s16(soft[2 * t + 1]);

		for (int k = 0; k < 4; k++) {
			uint16x8_t m = vreinterpretq_u16_s16(vmlaq_s16(vmulq_s16(sa[k], vx0), sb[k], vx1));
			uint16x8_t e0 = vaddq_u16(old[k], m), e1 = vsubq_u16(old[k + 4], m);
			uint16x8_t o0 = vsubq_u16(old[k], m), o1 = vaddq_u16(old[k + 4], m);

			de[k] = vcgtq_s16(vreinterpretq_s16_u16(vsubq_u16(e1, e0)), vdupq_n_s16(0));
			dd[k] = vcgtq_s16(vreinterpretq_s16_u16(vsubq_u16(o1, o0)), vdupq_n_s16(0));
			even[k] = vbslq_u16(de[k], e1, e0);
			odd[k] = vbslq_u16(dd[k], o1, o0);
		}
		for (int k = 0; k < 4; k++) {
			old[2 * k] = vzip1q_u16(even[k], odd[k]);
			old[2 * k + 1] = vzip2q_u16(even[k], odd[k]);
			uint16x8_t dlo = vzip1q_u16(de[k], dd[k]);
			uint16x8_t dhi = vzip2q_u16(de[k], dd[k]);

			db[k] = vandq_u8(vuzp1q_u8(vreinterpretq_u8_u16(dlo), vreinterpretq_u8_u16(dhi)), weights);
		}
		uint8x16_t p01 = vpaddq_u8(db[0], db[1]);
		uint8x16_t p23 = vpaddq_u8(db[2], db[3]);
		uint8x16_t q = vpaddq_u8(p01, p23);
		uint8x8_t oct = vpadd_u8(vget_low_u8(q), vget_high_u8(q));

		v->decisions[t] = vget_lane_u64(vreinterpret_u64_u8(oct), 0);
	}
	for (int k = 0; k < 8; k++)
		vst1q_u16(metric + 8 * k, old[k]);
}

#elif !defined(VITERBI_SCALAR) && defined(__SSE2__) && \
	defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#include <emmintrin.h>

static void run(struct viterbi *v, const int8_t *soft, int nbits, uint16_t *metric)
{
	static const int16_t sa_tab[4][8] = { V_ROW8(V_SA, 0), V_ROW8(V_SA, 8), V_ROW8(V_SA, 16), V_ROW8(V_SA, 24) };
	static const int16_t sb_tab[4][8] = { V_ROW8(V_SB, 0), V_ROW8(V_SB, 8), V_ROW8(V_SB, 16), V_ROW8(V_SB, 24) };
	const __m128i zero = _mm_setzero_si128();
	__m128i sa[4], sb[4], old[8], even[4], odd[4], de[4], dd[4];

	for (int k = 0; k < 4; k++) {
		sa[k] = _mm_loadu_si128((const __m128i *)sa_tab[k]);
		sb[k] = _mm_loadu_si128((const __m128i *)sb_tab[k]);
	}
	for (int k = 0; k < 8; k++)
		old[k] = _mm_loadu_si128((const __m128i *)(metric + 8 * k));
	for (int t = 0; t < nbits; t++) {
		__m128i vx0 = _mm_set1_epi16((int16_t)soft[2 * t]);
		__m128i vx1 = _mm_set1_epi16((int16_t)soft[2 * t + 1]);
		uint64_t d = 0;

		for (int k = 0; k < 4; k++) {
			__m128i m = _mm_add_epi16(_mm_mullo_epi16(sa[k], vx0), _mm_mullo_epi16(sb[k], vx1));
			__m128i e0 = _mm_add_epi16(old[k], m), e1 = _mm_sub_epi16(old[k + 4], m);
			__m128i o0 = _mm_sub_epi16(old[k], m), o1 = _mm_add_epi16(old[k + 4], m);

			de[k] = _mm_cmpgt_epi16(_mm_sub_epi16(e1, e0), zero);
			dd[k] = _mm_cmpgt_epi16(_mm_sub_epi16(o1, o0), zero);
			even[k] = _mm_or_si128(_mm_and_si128(e1, de[k]), _mm_andnot_si128(de[k], e0));
			odd[k] = _mm_or_si128(_mm_and_si128(o1, dd[k]), _mm_andnot_si128(dd[k], o0));
		}
		for (int k = 0; k < 4; k++) {
			__m128i dlo = _mm_unpacklo_epi16(de[k], dd[k]);
			__m128i dhi = _mm_unpackhi_epi16(de[k], dd[k]);

			old[2 * k] = _mm_unpacklo_epi16(even[k], odd[k]);
			old[2 * k + 1] = _mm_unpackhi_epi16(even[k], odd[k]);
			d |= (uint64_t)(unsigned int)_mm_movemask_epi8(_mm_packs_epi16(dlo, dhi)) << (16 * k);
		}
		v->decisions[t] = d;
	}
	for (int k = 0; k < 8; k++)
		_mm_storeu_si128((__m128i *)(metric + 8 * k), old[k]);
}

#else

static void run(struct viterbi *v, const int8_t *soft, int nbits, uint16_t *metric)
{
	static const int sa[32] = {
		V_SA(0), V_SA(1), V_SA(2), V_SA(3), V_SA(4), V_SA(5), V_SA(6), V_SA(7),
		V_SA(8), V_SA(9), V_SA(10), V_SA(11), V_SA(12), V_SA(13), V_SA(14), V_SA(15),
		V_SA(16), V_SA(17), V_SA(18), V_SA(19), V_SA(20), V_SA(21), V_SA(22), V_SA(23),
		V_SA(24), V_SA(25), V_SA(26), V_SA(27), V_SA(28), V_SA(29), V_SA(30), V_SA(31),
	};
	static const int sb[32] = {
		V_SB(0), V_SB(1), V_SB(2), V_SB(3), V_SB(4), V_SB(5), V_SB(6), V_SB(7),
		V_SB(8), V_SB(9), V_SB(10), V_SB(11), V_SB(12), V_SB(13), V_SB(14), V_SB(15),
		V_SB(16), V_SB(17), V_SB(18), V_SB(19), V_SB(20), V_SB(21), V_SB(22), V_SB(23),
		V_SB(24), V_SB(25), V_SB(26), V_SB(27), V_SB(28), V_SB(29), V_SB(30), V_SB(31),
	};
	uint16_t next[STATES];

	for (int t = 0; t < nbits; t++) {
		int x0 = soft[2 * t], x1 = soft[2 * t + 1];
		uint64_t d = 0;

		for (unsigned int j = 0; j < 32; j++) {
			uint16_t m = (uint16_t)(sa[j] * x0 + sb[j] * x1);
			uint16_t e0 = (uint16_t)(metric[j] + m), e1 = (uint16_t)(metric[j + 32] - m);
			uint16_t o0 = (uint16_t)(metric[j] - m), o1 = (uint16_t)(metric[j + 32] + m);

			if ((int16_t)(uint16_t)(e1 - e0) > 0) {
				next[2 * j] = e1;
				d |= 1ull << (2 * j);
			} else {
				next[2 * j] = e0;
			}
			if ((int16_t)(uint16_t)(o1 - o0) > 0) {
				next[2 * j + 1] = o1;
				d |= 1ull << (2 * j + 1);
			} else {
				next[2 * j + 1] = o0;
			}
		}
		memcpy(metric, next, sizeof(next));
		v->decisions[t] = d;
	}
}

#endif
#undef V_ROW8
#undef V_SB
#undef V_SA

int viterbi_decode(struct viterbi *v, const int8_t *soft, int nbits, uint8_t *bits, int end_state)
{
	uint16_t metric[STATES];
	unsigned int state;

	if (nbits <= 0 || nbits > v->steps)
		return -1;
	/* The encoder starts in state 0: every other start is far behind. */
	for (int s = 0; s < STATES; s++)
		metric[s] = s ? (uint16_t)-8192 : 0;
	run(v, soft, nbits, metric);
	if (end_state >= 0) {
		state = (unsigned int)end_state & 63u;
	} else {
		state = 0;
		for (unsigned int s = 1; s < STATES; s++)
			if ((int16_t)(uint16_t)(metric[s] - metric[state]) > 0)
				state = s;
	}
	for (int t = nbits - 1; t >= 0; t--) {
		bits[t] = (uint8_t)(state & 1u);
		state = (state >> 1) | (unsigned int)((v->decisions[t] >> state) & 1u) << 5;
	}
	return 0;
}
