/* SPDX-License-Identifier: MIT */
/* Unified DSP TX engine co-resident with occupancy (occ.c) when built with DSP_WITH_TX=1.
 *
 * Uses a disjoint DTCM mailbox at 0x0080..0x00ff (leaving OCC_BOX at 0x0000..0x003f,
 * OCC_REQ/DONE at 0x0040..0x007f, and occ.c tables/BSS at 0x0100..0x7fff untouched) and
 * reuses 0x8000..0xfbff as the TX waveform/ring buffer while TX_CMD != 0. When TX_CMD == 0,
 * occ_main() serves occupancy requests identically with zero overhead.
 */
#ifndef DSP_TX_H
#define DSP_TX_H

#include <stdint.h>

#define DSP_TX_CAP_OFFSET	0x0014u		/* inside OCC_BOX: 'TX01' when DSP_WITH_TX=1 */
#define DSP_TX_CAP_MAGIC	0x31305854u	/* 'TX01' */

#define DSP_TX_MB_OFFSET	0x0080u		/* 32 words: 0x0080..0x00ff */
#define DSP_TX_UNIFIED_BUF	0x8000u		/* 7936 words (31,744 B) to 0xfc00 (stack below 0x10000) */
#define DSP_TX_UNIFIED_MAX_W	7936u
#define DSP_TX_UNIFIED_RING_W	4096u		/* power-of-two ring at 0x8000..0xbfff */
#define DSP_TX_UNIFIED_RING_M	(DSP_TX_UNIFIED_RING_W - 1u)

#define UTX_CMD_IDLE		0u
#define UTX_CMD_PLAY_ONCE	1u
#define UTX_CMD_PLAY_LOOP	2u
#define UTX_CMD_PLAY_RING	3u
#define UTX_CMD_PLAY_RING_I8	4u
#define UTX_CMD_LIVE_NCO	5u
#define UTX_CMD_MOD_GFSK	6u
#define UTX_CMD_MOD_LORA	7u
#define UTX_CMD_MOD_FMCW	8u
#define UTX_CMD_BENCH		9u

#define UTX_STATE_IDLE		0u
#define UTX_STATE_RUNNING	1u
#define UTX_STATE_DONE		2u

struct dsp_utx_box {
	volatile uint32_t state;	/* +0x00 */
	volatile uint32_t cmd;		/* +0x04 */
	volatile uint32_t reg_addr;	/* +0x08 (e.g. 0x8308fc08) */
	volatile uint32_t idle_word;	/* +0x0c */
	volatile uint32_t period_cyc;	/* +0x10 (0 = unpaced ~17.81 Msps) */
	volatile uint32_t buf_len;	/* +0x14 */
	volatile uint32_t ring_mask;	/* +0x18 */
	volatile uint32_t head;		/* +0x1c (written by WM/host) */
	volatile uint32_t tail;		/* +0x20 (written by DSP) */
	volatile uint32_t underruns;	/* +0x24 */
	volatile uint32_t samples_sent;	/* +0x28 */
	volatile int32_t  i_bias;	/* +0x2c */
	volatile int32_t  q_bias;	/* +0x30 */
	volatile int32_t  iq_gain_q14;	/* +0x34 */
	volatile int32_t  iq_phase_q14;	/* +0x38 */
	volatile uint32_t mod_amp;	/* +0x3c */
	volatile int32_t  mod_f0_inc;	/* +0x40 */
	volatile int32_t  mod_df_inc;	/* +0x44 */
	volatile uint32_t mod_p0;	/* +0x48 */
	volatile uint32_t mod_p1;	/* +0x4c */
	volatile uint32_t mod_p2;	/* +0x50 */
	volatile uint32_t mod_p3;	/* +0x54 */
	volatile uint32_t bench_count;	/* +0x58 */
	volatile uint32_t bench_sw;	/* +0x5c */
	volatile uint32_t bench_buf;	/* +0x60 */
	volatile uint32_t bench_paced;	/* +0x64 */
	volatile uint32_t sweeps_done;	/* +0x68 */
};

#define UTX_BOX ((struct dsp_utx_box *)(DTCM + DSP_TX_MB_OFFSET))
#define UTX_BUF ((volatile uint32_t *)(DTCM + DSP_TX_UNIFIED_BUF))
#define UTX_U8  ((volatile uint8_t *)(DTCM + DSP_TX_UNIFIED_BUF))
#define UTX_U16 ((volatile uint16_t *)(DTCM + DSP_TX_UNIFIED_BUF))

/* 64-entry quarter-wave sine table (compact: 130 bytes) with linear interpolation to 10-bit phase. */
static const uint16_t utx_sin_q64[65] = {
	    0,   804,  1608,  2411,  3212,  4011,  4808,  5602,
	 6393,  7180,  7962,  8740,  9512, 10278, 11039, 11793,
	12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
	18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
	23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
	27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
	30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971,
	32138, 32285, 32412, 32521, 32610, 32679, 32728, 32757,
	32767
};

static inline int32_t utx_sin10(uint32_t p10)
{
	uint32_t q = (p10 >> 8) & 3u;
	uint32_t x = (q & 1u) ? (256u - (p10 & 0xffu)) : (p10 & 0xffu);
	uint32_t idx = x >> 2;
	uint32_t frac = x & 3u;
	int32_t a = utx_sin_q64[idx];
	int32_t b = (idx < 64u) ? utx_sin_q64[idx + 1u] : 32767;
	int32_t v = a + (((b - a) * (int32_t)frac) >> 2);
	return (q & 2u) ? -v : v;
}

static inline uint32_t utx_pack(int32_t iv, int32_t qv,
				int32_t ib, int32_t qb, int32_t gq14, int32_t pq14)
{
	int32_t io = iv + ((qv * pq14) >> 14) + ib;
	int32_t qo = ((qv * gq14) >> 14) + qb;
	if (io < -2048) io = -2048; else if (io > 2047) io = 2047;
	if (qo < -2048) qo = -2048; else if (qo > 2047) qo = 2047;
	return (((uint32_t)io & 0xfffu) << 16) | ((uint32_t)qo & 0xfffu);
}

static void utx_play_buf(int oneshot)
{
	volatile uint32_t *reg = (volatile uint32_t *)(uintptr_t)UTX_BOX->reg_addr;
	const volatile uint32_t *src = UTX_BUF;
	uint32_t len = UTX_BOX->buf_len;
	uint32_t period = UTX_BOX->period_cyc;
	uint32_t sent = 0, expect = oneshot ? UTX_CMD_PLAY_ONCE : UTX_CMD_PLAY_LOOP;

	if (!len || len > DSP_TX_UNIFIED_MAX_W) {
		UTX_BOX->cmd = UTX_CMD_IDLE;
		UTX_BOX->state = UTX_STATE_DONE;
		return;
	}
	UTX_BOX->state = UTX_STATE_RUNNING;
	if (period == 0) {
		do {
			uint32_t i = 0;
			for (; i + 8u <= len; i += 8u) {
				*reg = src[i + 0]; *reg = src[i + 1];
				*reg = src[i + 2]; *reg = src[i + 3];
				*reg = src[i + 4]; *reg = src[i + 5];
				*reg = src[i + 6]; *reg = src[i + 7];
			}
			for (; i < len; i++)
				*reg = src[i];
			sent += len;
			UTX_BOX->samples_sent = sent;
		} while (!oneshot && UTX_BOX->cmd == UTX_CMD_PLAY_LOOP);
	} else {
		uint32_t next = cycles();
		do {
			for (uint32_t i = 0; i < len; i++) {
				uint32_t v = src[i];
				while ((int32_t)(cycles() - next) < 0) {}
				*reg = v;
				next += period;
				if ((i & 63u) == 63u && UTX_BOX->cmd != expect)
					goto out;
			}
			sent += len;
			UTX_BOX->samples_sent = sent;
		} while (!oneshot && UTX_BOX->cmd == UTX_CMD_PLAY_LOOP);
	}
out:
	*reg = UTX_BOX->idle_word;
	if (oneshot)
		UTX_BOX->cmd = UTX_CMD_IDLE;
	UTX_BOX->state = UTX_STATE_DONE;
}

static void utx_play_ring(int packed_i8)
{
	volatile uint32_t *reg = (volatile uint32_t *)(uintptr_t)UTX_BOX->reg_addr;
	volatile uint32_t *ring = UTX_BUF;
	uint32_t mask = UTX_BOX->ring_mask ? UTX_BOX->ring_mask : DSP_TX_UNIFIED_RING_M;
	uint32_t period = UTX_BOX->period_cyc ? UTX_BOX->period_cyc : 40u;
	uint32_t idle = UTX_BOX->idle_word;
	int32_t ib = UTX_BOX->i_bias, qb = UTX_BOX->q_bias;
	int32_t gq = UTX_BOX->iq_gain_q14 ? UTX_BOX->iq_gain_q14 : 16384;
	int32_t pq = UTX_BOX->iq_phase_q14;
	int32_t scale = UTX_BOX->mod_amp ? (int32_t)UTX_BOX->mod_amp : 768;
	uint32_t next = cycles(), tail = UTX_BOX->tail, sent = 0, und = 0;
	uint32_t expect = packed_i8 ? UTX_CMD_PLAY_RING_I8 : UTX_CMD_PLAY_RING;

	UTX_BOX->state = UTX_STATE_RUNNING;
	while (UTX_BOX->cmd == expect) {
		uint32_t head = UTX_BOX->head;
		if (!packed_i8) {
			uint32_t v;
			if (tail != head) {
				v = ring[tail & mask];
				UTX_BOX->tail = ++tail;
				sent++;
			} else {
				v = idle;
				UTX_BOX->underruns = ++und;
			}
			while ((int32_t)(cycles() - next) < 0) {}
			*reg = v;
			next += period;
		} else {
			uint32_t w0, w1;
			if (tail != head) {
				uint32_t pk = ring[tail & mask];
				UTX_BOX->tail = ++tail;
				w0 = utx_pack(((int8_t)(pk & 0xffu) * scale) >> 7,
					      ((int8_t)((pk >> 8) & 0xffu) * scale) >> 7,
					      ib, qb, gq, pq);
				w1 = utx_pack(((int8_t)((pk >> 16) & 0xffu) * scale) >> 7,
					      ((int8_t)((pk >> 24) & 0xffu) * scale) >> 7,
					      ib, qb, gq, pq);
				sent += 2u;
			} else {
				w0 = w1 = idle;
				und += 2u;
				UTX_BOX->underruns = und;
			}
			while ((int32_t)(cycles() - next) < 0) {}
			*reg = w0;
			next += period;
			while ((int32_t)(cycles() - next) < 0) {}
			*reg = w1;
			next += period;
		}
		if ((sent & 255u) == 0u)
			UTX_BOX->samples_sent = sent;
	}
	*reg = idle;
	UTX_BOX->samples_sent = sent;
	UTX_BOX->state = UTX_STATE_DONE;
}

static void utx_live_nco(void)
{
	volatile uint32_t *reg = (volatile uint32_t *)(uintptr_t)UTX_BOX->reg_addr;
	uint32_t period = UTX_BOX->period_cyc < 64u ? 64u : UTX_BOX->period_cyc;
	uint32_t phase = 0, sent = 0, next = cycles();

	UTX_BOX->state = UTX_STATE_RUNNING;
	while (UTX_BOX->cmd == UTX_CMD_LIVE_NCO) {
		uint32_t inc = (uint32_t)UTX_BOX->mod_f0_inc;
		int32_t amp = (int32_t)UTX_BOX->mod_amp;
		int32_t ib = UTX_BOX->i_bias, qb = UTX_BOX->q_bias;
		int32_t gq = UTX_BOX->iq_gain_q14 ? UTX_BOX->iq_gain_q14 : 16384;
		int32_t pq = UTX_BOX->iq_phase_q14;
		for (uint32_t k = 0; k < 256u; k++) {
			uint32_t p10 = phase >> 22;
			uint32_t w = utx_pack((utx_sin10(p10 + 256u) * amp) >> 15,
					      (utx_sin10(p10) * amp) >> 15, ib, qb, gq, pq);
			while ((int32_t)(cycles() - next) < 0) {}
			*reg = w;
			next += period;
			phase += inc;
		}
		sent += 256u;
		UTX_BOX->samples_sent = sent;
	}
	*reg = UTX_BOX->idle_word;
	UTX_BOX->state = UTX_STATE_DONE;
}

static void utx_mod_fmcw(void)
{
	volatile uint32_t *reg = (volatile uint32_t *)(uintptr_t)UTX_BOX->reg_addr;
	uint32_t period = UTX_BOX->period_cyc < 64u ? 64u : UTX_BOX->period_cyc;
	uint32_t slen = UTX_BOX->mod_p0 < 64u ? 4096u : UTX_BOX->mod_p0;
	uint32_t tri = UTX_BOX->mod_p1 & 1u;
	int32_t f0 = UTX_BOX->mod_f0_inc, df = UTX_BOX->mod_df_inc;
	int32_t amp = (int32_t)UTX_BOX->mod_amp, ib = UTX_BOX->i_bias, qb = UTX_BOX->q_bias;
	int32_t gq = UTX_BOX->iq_gain_q14 ? UTX_BOX->iq_gain_q14 : 16384, pq = UTX_BOX->iq_phase_q14;
	uint32_t phase = 0, sent = 0, sweeps = 0, next = cycles();

	UTX_BOX->state = UTX_STATE_RUNNING;
	while (UTX_BOX->cmd == UTX_CMD_MOD_FMCW) {
		int32_t freq = f0;
		for (uint32_t i = 0; i < slen; i++) {
			uint32_t p10 = phase >> 22;
			uint32_t w = utx_pack((utx_sin10(p10 + 256u) * amp) >> 15,
					      (utx_sin10(p10) * amp) >> 15, ib, qb, gq, pq);
			while ((int32_t)(cycles() - next) < 0) {}
			*reg = w;
			next += period;
			phase += (uint32_t)freq;
			freq += df;
			if ((i & 127u) == 127u && UTX_BOX->cmd != UTX_CMD_MOD_FMCW)
				goto out;
		}
		if (tri) {
			for (uint32_t i = 0; i < slen; i++) {
				uint32_t p10 = phase >> 22;
				uint32_t w = utx_pack((utx_sin10(p10 + 256u) * amp) >> 15,
						      (utx_sin10(p10) * amp) >> 15, ib, qb, gq, pq);
				while ((int32_t)(cycles() - next) < 0) {}
				*reg = w;
				next += period;
				phase += (uint32_t)freq;
				freq -= df;
				if ((i & 127u) == 127u && UTX_BOX->cmd != UTX_CMD_MOD_FMCW)
					goto out;
			}
			sent += slen;
		}
		sent += slen;
		UTX_BOX->samples_sent = sent;
		UTX_BOX->sweeps_done = ++sweeps;
	}
out:
	*reg = UTX_BOX->idle_word;
	UTX_BOX->state = UTX_STATE_DONE;
}

static void utx_bench(void)
{
	volatile uint32_t *reg = (volatile uint32_t *)(uintptr_t)UTX_BOX->reg_addr;
	const volatile uint32_t *src = UTX_BUF;
	uint32_t w = UTX_BOX->idle_word;
	uint32_t n = (UTX_BOX->bench_count == 0 || UTX_BOX->bench_count > 65536u) ? 8192u : UTX_BOX->bench_count;
	n &= ~7u;
	UTX_BOX->bench_count = n;

	uint32_t c0 = cycles();
	for (uint32_t i = 0; i < n; i += 8u) {
		*reg = w; *reg = w; *reg = w; *reg = w;
		*reg = w; *reg = w; *reg = w; *reg = w;
	}
	UTX_BOX->bench_sw = cycles() - c0;

	c0 = cycles();
	for (uint32_t i = 0; i < n; i += 8u) {
		uint32_t off = i & 1023u;
		*reg = src[off + 0]; *reg = src[off + 1];
		*reg = src[off + 2]; *reg = src[off + 3];
		*reg = src[off + 4]; *reg = src[off + 5];
		*reg = src[off + 6]; *reg = src[off + 7];
	}
	UTX_BOX->bench_buf = cycles() - c0;

	uint32_t next = cycles();
	c0 = next;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t v = src[i & 1023u];
		while ((int32_t)(cycles() - next) < 0) {}
		*reg = v;
		next += 1u;
	}
	UTX_BOX->bench_paced = cycles() - c0;
	*reg = w;
	UTX_BOX->cmd = UTX_CMD_IDLE;
	UTX_BOX->state = UTX_STATE_DONE;
}

static void dsp_tx_init(void)
{
	W(DSP_TX_CAP_OFFSET) = DSP_TX_CAP_MAGIC;
	UTX_BOX->cmd = UTX_CMD_IDLE;
	UTX_BOX->state = UTX_STATE_IDLE;
}

static void dsp_tx_poll(void)
{
	uint32_t cmd = UTX_BOX->cmd;
	if (cmd == UTX_CMD_IDLE)
		return;
	switch (cmd) {
	case UTX_CMD_PLAY_ONCE:
		utx_play_buf(1);
		break;
	case UTX_CMD_PLAY_LOOP:
		utx_play_buf(0);
		break;
	case UTX_CMD_PLAY_RING:
		utx_play_ring(0);
		break;
	case UTX_CMD_PLAY_RING_I8:
		utx_play_ring(1);
		break;
	case UTX_CMD_LIVE_NCO:
		utx_live_nco();
		break;
	case UTX_CMD_MOD_FMCW:
		utx_mod_fmcw();
		break;
	case UTX_CMD_BENCH:
		utx_bench();
		break;
	default:
		UTX_BOX->cmd = UTX_CMD_IDLE;
		UTX_BOX->state = UTX_STATE_DONE;
		break;
	}
}

#endif /* DSP_TX_H */
