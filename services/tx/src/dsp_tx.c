#include <stdint.h>
#include "dsp_layout.h"

#define BOX      ((struct dsp_tx_box *)DSP_TX_DTCM_BASE)
#define BUF      ((volatile uint32_t *)(DSP_TX_DTCM_BASE + DSP_TX_BUF_OFFSET))
#define BUF_U8   ((volatile uint8_t *)(DSP_TX_DTCM_BASE + DSP_TX_BUF_OFFSET))
#define BUF_U16  ((volatile uint16_t *)(DSP_TX_DTCM_BASE + DSP_TX_BUF_OFFSET))

static inline uint32_t rdcyc(void)
{
	uint32_t v;
	__asm__ volatile("rdcycle %0" : "=r"(v));
	return v;
}

/* 256-entry quarter-wave sine LUT (0..pi/2, scaled 0..32767) in ITCM .rodata */
static const uint16_t sin_qtr[257] = {
	    0,   201,   402,   603,   804,  1005,  1206,  1407,
	 1608,  1809,  2009,  2210,  2411,  2611,  2811,  3012,
	 3212,  3412,  3612,  3812,  4011,  4211,  4410,  4609,
	 4808,  5007,  5205,  5404,  5602,  5800,  5998,  6195,
	 6393,  6590,  6787,  6983,  7180,  7376,  7571,  7767,
	 7962,  8157,  8351,  8546,  8740,  8933,  9126,  9319,
	 9512,  9704,  9896, 10087, 10278, 10469, 10660, 10850,
	11039, 11228, 11417, 11605, 11793, 11980, 12167, 12353,
	12539, 12725, 12910, 13094, 13279, 13462, 13645, 13828,
	14010, 14191, 14372, 14553, 14732, 14912, 15091, 15269,
	15446, 15623, 15800, 15976, 16151, 16325, 16499, 16673,
	16846, 17018, 17189, 17360, 17530, 17700, 17869, 18037,
	18204, 18371, 18537, 18703, 18868, 19032, 19195, 19357,
	19519, 19680, 19841, 20000, 20159, 20317, 20475, 20631,
	20787, 20942, 21097, 21250, 21403, 21554, 21705, 21856,
	22005, 22154, 22301, 22448, 22594, 22739, 22884, 23027,
	23170, 23311, 23452, 23592, 23731, 23870, 24007, 24143,
	24279, 24413, 24547, 24680, 24811, 24942, 25072, 25201,
	25329, 25456, 25582, 25708, 25832, 25955, 26077, 26198,
	26319, 26438, 26556, 26673, 26790, 26905, 27019, 27133,
	27245, 27356, 27466, 27575, 27683, 27790, 27896, 28001,
	28105, 28208, 28310, 28410, 28510, 28609, 28706, 28802,
	28898, 28992, 29085, 29177, 29268, 29358, 29447, 29534,
	29621, 29706, 29791, 29874, 29956, 30037, 30117, 30195,
	30273, 30349, 30424, 30498, 30571, 30643, 30714, 30783,
	30852, 30919, 30985, 31050, 31113, 31176, 31237, 31297,
	31356, 31414, 31470, 31526, 31580, 31633, 31685, 31736,
	31785, 31833, 31880, 31926, 31971, 32014, 32057, 32098,
	32138, 32176, 32214, 32250, 32285, 32318, 32351, 32382,
	32412, 32441, 32469, 32495, 32521, 32545, 32568, 32589,
	32610, 32629, 32647, 32664, 32679, 32693, 32706, 32718,
	32728, 32737, 32745, 32752, 32757, 32761, 32764, 32766,
	32767
};

/* Raised-cosine / Gaussian BT=0.5 3-symbol edge ramp (16 steps, Q15) for fast on-DSP GFSK */
static const int16_t gfsk_ramp16[16] = {
	-32200, -31000, -28800, -25400, -20800, -15100,  -8700,  -1900,
	  4900,  11400,  17200,  22100,  26000,  28900,  30800,  32000
};

static inline int32_t lut_sin(uint32_t p10)
{
	uint32_t q = (p10 >> 8) & 3u;
	uint32_t idx = p10 & 0xffu;
	int32_t v = ((q & 1u) == 0u) ? (int32_t)sin_qtr[idx] : (int32_t)sin_qtr[256u - idx];
	return (q & 2u) ? -v : v;
}

/* Apply live IQ gain/phase pre-distortion + DC/LO bias and pack into BN +0xfc08 word.
 *   I_out = I + (Q * phase_q14 >> 14) + i_bias
 *   Q_out = (Q * gain_q14 >> 14) + q_bias
 */
static inline uint32_t predist_pack(int32_t iv, int32_t qv,
				    int32_t ib, int32_t qb,
				    int32_t gq14, int32_t pq14)
{
	int32_t io = iv + ((qv * pq14) >> 14) + ib;
	int32_t qo = ((qv * gq14) >> 14) + qb;
	if (io < -2048) io = -2048; else if (io > 2047) io = 2047;
	if (qo < -2048) qo = -2048; else if (qo > 2047) qo = 2047;
	return (((uint32_t)io & 0xfffu) << 16) | ((uint32_t)qo & 0xfffu);
}

static void run_bench(void)
{
	volatile uint32_t *reg = (volatile uint32_t *)(uintptr_t)BOX->reg_addr;
	uint32_t w = BOX->idle_word;
	uint32_t n = BOX->bench_count;
	if (n == 0 || n > 65536u) n = 8192u;
	n &= ~7u;
	BOX->bench_count = n;

	uint32_t c0 = rdcyc();
	for (uint32_t i = 0; i < n; i += 8) {
		*reg = w; *reg = w; *reg = w; *reg = w;
		*reg = w; *reg = w; *reg = w; *reg = w;
	}
	BOX->bench_sw_cyc = rdcyc() - c0;

	const uint32_t *src = (const uint32_t *)BUF;
	c0 = rdcyc();
	for (uint32_t i = 0; i < n; i += 8) {
		uint32_t off = i & 1023u;
		*reg = src[off + 0]; *reg = src[off + 1];
		*reg = src[off + 2]; *reg = src[off + 3];
		*reg = src[off + 4]; *reg = src[off + 5];
		*reg = src[off + 6]; *reg = src[off + 7];
	}
	BOX->bench_buf_cyc = rdcyc() - c0;

	uint32_t next = rdcyc();
	c0 = next;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t v = src[i & 1023u];
		while ((int32_t)(rdcyc() - next) < 0) {}
		*reg = v;
		next += 1u;
	}
	BOX->bench_paced_cyc = rdcyc() - c0;

	*reg = w;
	BOX->cmd = DSP_CMD_IDLE;
	BOX->state = DSP_STATE_DONE;
}

static void run_play_loop(int oneshot)
{
	volatile uint32_t *reg = (volatile uint32_t *)(uintptr_t)BOX->reg_addr;
	const uint32_t *src = (const uint32_t *)BUF;
	uint32_t len = BOX->buf_len;
	uint32_t period = BOX->period_cycles;
	uint32_t sent = 0;
	if (len == 0 || len > DSP_TX_BUF_MAX_W) {
		BOX->cmd = DSP_CMD_IDLE;
		BOX->state = DSP_STATE_DONE;
		return;
	}
	BOX->state = DSP_STATE_RUNNING;
	if (period == 0) {
		do {
			uint32_t i = 0;
			for (; i + 8 <= len; i += 8) {
				*reg = src[i + 0]; *reg = src[i + 1];
				*reg = src[i + 2]; *reg = src[i + 3];
				*reg = src[i + 4]; *reg = src[i + 5];
				*reg = src[i + 6]; *reg = src[i + 7];
			}
			for (; i < len; i++) *reg = src[i];
			sent += len;
			BOX->samples_sent = sent;
		} while (!oneshot && BOX->cmd == DSP_CMD_PLAY_LOOP);
	} else {
		uint32_t next = rdcyc();
		uint32_t expect_cmd = oneshot ? DSP_CMD_PLAY_ONCE : DSP_CMD_PLAY_LOOP;
		do {
			for (uint32_t i = 0; i < len; i++) {
				uint32_t v = src[i];
				while ((int32_t)(rdcyc() - next) < 0) {}
				*reg = v;
				next += period;
				if ((i & 63u) == 63u && BOX->cmd != expect_cmd)
					goto stop;
			}
			sent += len;
			BOX->samples_sent = sent;
		} while (!oneshot && BOX->cmd == DSP_CMD_PLAY_LOOP);
	}
stop:
	*reg = BOX->idle_word;
	if (oneshot) BOX->cmd = DSP_CMD_IDLE;
	BOX->state = DSP_STATE_DONE;
}

static void run_play_ring(int packed_i8)
{
	volatile uint32_t *reg = (volatile uint32_t *)(uintptr_t)BOX->reg_addr;
	volatile uint32_t *ring = BUF;
	uint32_t mask = BOX->ring_mask;
	uint32_t period = BOX->period_cycles;
	uint32_t idle = BOX->idle_word;
	int32_t ib = BOX->i_bias, qb = BOX->q_bias;
	int32_t gq = BOX->iq_gain_q14, pq = BOX->iq_phase_q14;
	int32_t scale = (int32_t)BOX->mod_amp; /* amp for i8 mode (default 768 -> <<3) */
	if (period == 0) period = 40u;
	if (scale == 0) scale = 768;

	BOX->state = DSP_STATE_RUNNING;
	uint32_t next = rdcyc();
	uint32_t tail = BOX->tail;
	uint32_t sent = 0, und = 0;
	uint32_t expect = packed_i8 ? DSP_CMD_PLAY_RING_I8 : DSP_CMD_PLAY_RING;

	while (BOX->cmd == expect) {
		uint32_t head = BOX->head;
		if (!packed_i8) {
			uint32_t v;
			if (tail != head) {
				v = ring[tail & mask];
				tail++;
				BOX->tail = tail;
				sent++;
			} else {
				v = idle;
				und++;
				BOX->underruns = und;
			}
			while ((int32_t)(rdcyc() - next) < 0) {}
			*reg = v;
			next += period;
		} else {
			uint32_t w0, w1;
			if (tail != head) {
				uint32_t pk = ring[tail & mask];
				tail++;
				BOX->tail = tail;
				int32_t i0 = ((int8_t)(pk & 0xffu) * scale) >> 7;
				int32_t q0 = ((int8_t)((pk >> 8) & 0xffu) * scale) >> 7;
				int32_t i1 = ((int8_t)((pk >> 16) & 0xffu) * scale) >> 7;
				int32_t q1 = ((int8_t)((pk >> 24) & 0xffu) * scale) >> 7;
				w0 = predist_pack(i0, q0, ib, qb, gq, pq);
				w1 = predist_pack(i1, q1, ib, qb, gq, pq);
				sent += 2u;
			} else {
				w0 = w1 = idle;
				und += 2u;
				BOX->underruns = und;
			}
			while ((int32_t)(rdcyc() - next) < 0) {}
			*reg = w0;
			next += period;
			while ((int32_t)(rdcyc() - next) < 0) {}
			*reg = w1;
			next += period;
		}
		if ((sent & 255u) == 0u) BOX->samples_sent = sent;
	}
	*reg = idle;
	BOX->samples_sent = sent;
	BOX->state = DSP_STATE_DONE;
}

/* Real-time phase-coherent complex NCO with live IQ/LO pre-distortion (up to 10 Msps) */
static void run_live_nco(void)
{
	volatile uint32_t *reg = (volatile uint32_t *)(uintptr_t)BOX->reg_addr;
	uint32_t period = BOX->period_cycles;
	if (period < 64u) period = 64u;
	uint32_t phase = 0, sent = 0;
	uint32_t next = rdcyc();
	BOX->state = DSP_STATE_RUNNING;

	while (BOX->cmd == DSP_CMD_LIVE_NCO) {
		uint32_t inc = (uint32_t)BOX->mod_f0_inc;
		int32_t amp = (int32_t)BOX->mod_amp;
		int32_t ib = BOX->i_bias, qb = BOX->q_bias;
		int32_t gq = BOX->iq_gain_q14, pq = BOX->iq_phase_q14;
		for (uint32_t k = 0; k < 256u; k++) {
			uint32_t p10 = phase >> 22;
			int32_t iv = (lut_sin(p10 + 256u) * amp) >> 15;
			int32_t qv = (lut_sin(p10) * amp) >> 15;
			uint32_t w = predist_pack(iv, qv, ib, qb, gq, pq);
			while ((int32_t)(rdcyc() - next) < 0) {}
			*reg = w;
			next += period;
			phase += inc;
		}
		sent += 256u;
		BOX->samples_sent = sent;
	}
	*reg = BOX->idle_word;
	BOX->state = DSP_STATE_DONE;
}

/* Real-time continuous / triangular FMCW Radar & VNA chirp generator (up to 10 Msps) */
static void run_mod_fmcw(void)
{
	volatile uint32_t *reg = (volatile uint32_t *)(uintptr_t)BOX->reg_addr;
	uint32_t period = BOX->period_cycles;
	if (period < 64u) period = 64u;
	uint32_t sweep_len = BOX->mod_param0;
	if (sweep_len < 64u) sweep_len = 4096u;
	uint32_t tri = BOX->mod_param1 & 1u;
	int32_t f0 = BOX->mod_f0_inc;
	int32_t df = BOX->mod_df_inc;
	int32_t amp = (int32_t)BOX->mod_amp;
	int32_t ib = BOX->i_bias, qb = BOX->q_bias;
	int32_t gq = BOX->iq_gain_q14, pq = BOX->iq_phase_q14;

	uint32_t phase = 0, sent = 0, sweeps = 0;
	uint32_t next = rdcyc();
	BOX->state = DSP_STATE_RUNNING;

	while (BOX->cmd == DSP_CMD_MOD_FMCW) {
		int32_t freq = f0;
		for (uint32_t i = 0; i < sweep_len; i++) {
			uint32_t p10 = phase >> 22;
			int32_t iv = (lut_sin(p10 + 256u) * amp) >> 15;
			int32_t qv = (lut_sin(p10) * amp) >> 15;
			uint32_t w = predist_pack(iv, qv, ib, qb, gq, pq);
			while ((int32_t)(rdcyc() - next) < 0) {}
			*reg = w;
			next += period;
			phase += (uint32_t)freq;
			freq += df;
			if ((i & 127u) == 127u && BOX->cmd != DSP_CMD_MOD_FMCW)
				goto done;
		}
		if (tri) {
			for (uint32_t i = 0; i < sweep_len; i++) {
				uint32_t p10 = phase >> 22;
				int32_t iv = (lut_sin(p10 + 256u) * amp) >> 15;
				int32_t qv = (lut_sin(p10) * amp) >> 15;
				uint32_t w = predist_pack(iv, qv, ib, qb, gq, pq);
				while ((int32_t)(rdcyc() - next) < 0) {}
				*reg = w;
				next += period;
				phase += (uint32_t)freq;
				freq -= df;
				if ((i & 127u) == 127u && BOX->cmd != DSP_CMD_MOD_FMCW)
					goto done;
			}
			sent += sweep_len;
		}
		sent += sweep_len;
		sweeps++;
		BOX->samples_sent = sent;
		BOX->mod_sweeps = sweeps;
	}
done:
	*reg = BOX->idle_word;
	BOX->state = DSP_STATE_DONE;
}

/* Real-time on-DSP GFSK / 2-FSK packet modulator (BLE / ESB / custom FSK!)
 * Host writes raw bytes to DTCM 0x00200100.
 *   mod_param0 = samples per bit (sps, e.g. 8 at 8 Msps = 1 Mbps, or 16 at 8 Msps = 500 kbps)
 *   mod_param1 = dev_inc (peak deviation phase_inc per sample)
 *   mod_param2 = nbits (number of bits to modulate)
 *   mod_param3 = loop (1 = repeat packet continuously, 0 = send once)
 *   mod_f0_inc = IF carrier offset phase_inc per sample
 */
static void run_mod_gfsk(void)
{
	volatile uint32_t *reg = (volatile uint32_t *)(uintptr_t)BOX->reg_addr;
	uint32_t period = BOX->period_cycles;
	if (period < 64u) period = 80u; /* default 8.000 Msps */
	uint32_t sps = BOX->mod_param0;
	if (sps < 4u) sps = 8u;
	int32_t dev = (int32_t)BOX->mod_param1;
	uint32_t nbits = BOX->mod_param2;
	uint32_t loop = BOX->mod_param3;
	int32_t f0 = BOX->mod_f0_inc;
	int32_t amp = (int32_t)BOX->mod_amp;
	int32_t ib = BOX->i_bias, qb = BOX->q_bias;
	int32_t gq = BOX->iq_gain_q14, pq = BOX->iq_phase_q14;

	if (nbits == 0 || nbits > 32768u) {
		BOX->cmd = DSP_CMD_IDLE;
		BOX->state = DSP_STATE_DONE;
		return;
	}
	uint32_t phase = 0, sent = 0, pkts = 0;
	uint32_t rstep = (16u << 16) / sps;
	uint32_t next = rdcyc();
	BOX->state = DSP_STATE_RUNNING;

	do {
		int32_t prev_b = ((BUF_U8[(nbits - 1u) >> 3] >> (7u - ((nbits - 1u) & 7u))) & 1u) ? 1 : -1;
		for (uint32_t b = 0; b < nbits; b++) {
			int32_t cur_b = ((BUF_U8[b >> 3] >> (7u - (b & 7u))) & 1u) ? 1 : -1;
			uint32_t racc = 0;
			for (uint32_t j = 0; j < sps; j++) {
				int32_t shape;
				if (cur_b == prev_b) {
					shape = cur_b * 32767;
				} else {
					uint32_t ridx = racc >> 16;
					if (ridx > 15u) ridx = 15u;
					shape = cur_b * (int32_t)gfsk_ramp16[ridx];
				}
				racc += rstep;
				int32_t freq = f0 + ((dev >> 15) * shape);
				uint32_t p10 = phase >> 22;
				int32_t iv = (lut_sin(p10 + 256u) * amp) >> 15;
				int32_t qv = (lut_sin(p10) * amp) >> 15;
				uint32_t w = predist_pack(iv, qv, ib, qb, gq, pq);
				while ((int32_t)(rdcyc() - next) < 0) {}
				*reg = w;
				next += period;
				phase += (uint32_t)freq;
			}
			prev_b = cur_b;
			sent += sps;
			if ((b & 15u) == 15u && BOX->cmd != DSP_CMD_MOD_GFSK)
				goto done;
		}
		pkts++;
		BOX->samples_sent = sent;
		BOX->mod_sweeps = pkts;
	} while (loop && BOX->cmd == DSP_CMD_MOD_GFSK);

done:
	*reg = BOX->idle_word;
	if (!loop) BOX->cmd = DSP_CMD_IDLE;
	BOX->state = DSP_STATE_DONE;
}

/* Real-time on-DSP LoRa / CSS (ELRS 2.4 GHz compatible!) Modulator
 * Host writes uint16_t symbol array (0..(2^SF - 1)) into DTCM 0x00200100.
 *   buf_len    = number of payload symbols
 *   mod_param0 = SF (5..12)
 *   mod_param1 = osr (oversampling ratio = Fs / BW, e.g. 16 for BW=500kHz @ 8Msps, or 10 for BW=800kHz @ 8Msps)
 *   mod_param2 = (loop << 16) | n_preamble (e.g. 8)
 *   mod_param3 = sync_word (e.g. 0x12 private / 0x34 public; encoded as two symbols: ((sw>>4)&0xf)*8, (sw&0xf)*8)
 *   mod_f0_inc = IF carrier offset phase_inc
 */
static void lora_emit_chirp(volatile uint32_t *reg, uint32_t *phase_p, uint32_t *next_p,
			    uint32_t period, uint32_t sf, uint32_t osr,
			    uint32_t sym, int down, uint32_t n_samps,
			    int32_t f0, int32_t amp, int32_t ib, int32_t qb, int32_t gq, int32_t pq)
{
	/* Pure 32-bit exact fixed-point chirp phase accumulator (no libgcc 64-bit div!) */
	uint32_t N_sym = 1u << sf;
	uint32_t bw_inc = (0x80000000u / osr) << 1u;
	uint32_t half_bw = bw_inc >> 1;
	uint32_t total_sym_samps = N_sym * osr;
	uint32_t u = sym << (20u - sf);
	uint32_t du = 0x100000u / total_sym_samps;
	if (du == 0) du = 1u;
	uint32_t phase = *phase_p;
	uint32_t next = *next_p;

	for (uint32_t n = 0; n < n_samps; n++) {
		int32_t f_off = (int32_t)(((uint64_t)(u & 0xfffffu) * (uint64_t)bw_inc) >> 20) - (int32_t)half_bw;
		if (down) f_off = -f_off;
		uint32_t p10 = phase >> 22;
		int32_t iv = (lut_sin(p10 + 256u) * amp) >> 15;
		int32_t qv = (lut_sin(p10) * amp) >> 15;
		uint32_t w = predist_pack(iv, qv, ib, qb, gq, pq);
		while ((int32_t)(rdcyc() - next) < 0) {}
		*reg = w;
		next += period;
		phase += (uint32_t)(f0 + f_off);
		u += du;
	}
	*phase_p = phase;
	*next_p = next;
}

static void run_mod_lora(void)
{
	volatile uint32_t *reg = (volatile uint32_t *)(uintptr_t)BOX->reg_addr;
	uint32_t period = BOX->period_cycles;
	if (period < 80u) period = 80u; /* 8.000 Msps */
	uint32_t sf = BOX->mod_param0;
	if (sf < 5u || sf > 12u) sf = 7u;
	uint32_t N_sym = 1u << sf;
	uint32_t osr = BOX->mod_param1;
	if (osr < 4u) osr = 16u; /* default 500 kHz @ 8 Msps */
	uint32_t n_pre = BOX->mod_param2 & 0xffffu;
	uint32_t loop = (BOX->mod_param2 >> 16) & 1u;
	uint32_t sw = BOX->mod_param3;
	uint32_t n_pay = BOX->buf_len;
	int32_t f0 = BOX->mod_f0_inc;
	int32_t amp = (int32_t)BOX->mod_amp;
	int32_t ib = BOX->i_bias, qb = BOX->q_bias;
	int32_t gq = BOX->iq_gain_q14, pq = BOX->iq_phase_q14;
	uint32_t sym_samps = N_sym * osr;

	uint32_t phase = 0, sent = 0, pkts = 0;
	uint32_t next = rdcyc();
	BOX->state = DSP_STATE_RUNNING;

	do {
		/* 1. Preamble upchirps (sym = 0) */
		for (uint32_t p = 0; p < n_pre; p++) {
			if (BOX->cmd != DSP_CMD_MOD_LORA) goto done;
			lora_emit_chirp(reg, &phase, &next, period, sf, osr, 0, 0, sym_samps,
					f0, amp, ib, qb, gq, pq);
			sent += sym_samps;
		}
		/* 2. Sync word (2 upchirps) */
		if (sw != 0) {
			uint32_t s1 = (((sw >> 4) & 0xfu) * 8u) & (N_sym - 1u);
			uint32_t s2 = ((sw & 0xfu) * 8u) & (N_sym - 1u);
			lora_emit_chirp(reg, &phase, &next, period, sf, osr, s1, 0, sym_samps, f0, amp, ib, qb, gq, pq);
			lora_emit_chirp(reg, &phase, &next, period, sf, osr, s2, 0, sym_samps, f0, amp, ib, qb, gq, pq);
			sent += 2u * sym_samps;
		}
		/* 3. SFD: 2.25 downchirps */
		lora_emit_chirp(reg, &phase, &next, period, sf, osr, 0, 1, sym_samps, f0, amp, ib, qb, gq, pq);
		lora_emit_chirp(reg, &phase, &next, period, sf, osr, 0, 1, sym_samps, f0, amp, ib, qb, gq, pq);
		lora_emit_chirp(reg, &phase, &next, period, sf, osr, 0, 1, sym_samps >> 2, f0, amp, ib, qb, gq, pq);
		sent += 2u * sym_samps + (sym_samps >> 2);
		/* 4. Payload symbols */
		for (uint32_t i = 0; i < n_pay; i++) {
			if (BOX->cmd != DSP_CMD_MOD_LORA) goto done;
			uint32_t sym = BUF_U16[i] & (N_sym - 1u);
			lora_emit_chirp(reg, &phase, &next, period, sf, osr, sym, 0, sym_samps,
					f0, amp, ib, qb, gq, pq);
			sent += sym_samps;
		}
		pkts++;
		BOX->samples_sent = sent;
		BOX->mod_sweeps = pkts;
	} while (loop && BOX->cmd == DSP_CMD_MOD_LORA);

done:
	*reg = BOX->idle_word;
	if (!loop) BOX->cmd = DSP_CMD_IDLE;
	BOX->state = DSP_STATE_DONE;
}

/* Real-time NBFM/WBFM modulator from s16 audio ring (2 audio samples per u32 word, upsampled by mod_param0!) */
static void run_mod_fm_ring(void)
{
	volatile uint32_t *reg = (volatile uint32_t *)(uintptr_t)BOX->reg_addr;
	volatile uint32_t *ring = BUF;
	uint32_t mask = BOX->ring_mask;
	uint32_t period = BOX->period_cycles;
	if (period < 64u) period = 80u; /* 8 Msps RF output */
	uint32_t osr = BOX->mod_param0; /* e.g. 160 for 50 ksps audio -> 8 Msps RF! */
	if (osr < 2u) osr = 160u;
	int32_t f0 = BOX->mod_f0_inc;
	int32_t dev = BOX->mod_df_inc; /* phase_inc at full-scale s16 (+32767) */
	int32_t amp = (int32_t)BOX->mod_amp;
	int32_t ib = BOX->i_bias, qb = BOX->q_bias;
	int32_t gq = BOX->iq_gain_q14, pq = BOX->iq_phase_q14;

	uint32_t phase = 0, tail = BOX->tail, sent = 0, und = 0;
	uint32_t next = rdcyc();
	BOX->state = DSP_STATE_RUNNING;

	while (BOX->cmd == DSP_CMD_MOD_FM_RING) {
		int16_t a[2] = { 0, 0 };
		if (tail != BOX->head) {
			uint32_t w = ring[tail & mask];
			tail++;
			BOX->tail = tail;
			a[0] = (int16_t)(w & 0xffffu);
			a[1] = (int16_t)(w >> 16);
		} else {
			und += 2u;
			BOX->underruns = und;
		}
		for (int s = 0; s < 2; s++) {
			int32_t freq = f0 + (int32_t)(((int64_t)a[s] * (int64_t)dev) >> 15);
			for (uint32_t k = 0; k < osr; k++) {
				uint32_t p10 = phase >> 22;
				int32_t iv = (lut_sin(p10 + 256u) * amp) >> 15;
				int32_t qv = (lut_sin(p10) * amp) >> 15;
				uint32_t outw = predist_pack(iv, qv, ib, qb, gq, pq);
				while ((int32_t)(rdcyc() - next) < 0) {}
				*reg = outw;
				next += period;
				phase += (uint32_t)freq;
			}
			sent += osr;
		}
		BOX->samples_sent = sent;
	}
	*reg = BOX->idle_word;
	BOX->state = DSP_STATE_DONE;
}

void dsp_tx_main(void)
{
	BOX->state = DSP_STATE_IDLE;
	BOX->cmd = DSP_CMD_IDLE;
	BOX->reg_addr = 0x8308fc08u;
	BOX->idle_word = 0x00000c00u;
	BOX->i_bias = 0;
	BOX->q_bias = -1024;
	BOX->iq_gain_q14 = 16384;
	BOX->iq_phase_q14 = 0;
	BOX->mod_amp = 650u;
	BOX->magic = DSP_TX_MAGIC;

	uint32_t hb = 0;
	for (;;) {
		BOX->heartbeat = ++hb;
		uint32_t c = BOX->cmd;
		if (c == DSP_CMD_BENCH)             run_bench();
		else if (c == DSP_CMD_PLAY_LOOP)    run_play_loop(0);
		else if (c == DSP_CMD_PLAY_ONCE)    run_play_loop(1);
		else if (c == DSP_CMD_PLAY_RING)    run_play_ring(0);
		else if (c == DSP_CMD_PLAY_RING_I8) run_play_ring(1);
		else if (c == DSP_CMD_LIVE_NCO)     run_live_nco();
		else if (c == DSP_CMD_MOD_FMCW)     run_mod_fmcw();
		else if (c == DSP_CMD_MOD_GFSK)     run_mod_gfsk();
		else if (c == DSP_CMD_MOD_LORA)     run_mod_lora();
		else if (c == DSP_CMD_MOD_FM_RING)  run_mod_fm_ring();
	}
}
