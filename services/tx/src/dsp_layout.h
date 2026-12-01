#ifndef DSP_TX_LAYOUT_H
#define DSP_TX_LAYOUT_H

#define DSP_TX_MAGIC       0x54584954u /* 'TXIT' v2.2 (all modulators verified) */
#define DSP_TX_DTCM_BASE   0x00200000u
#define DSP_TX_STACK_TOP   0x0020ff00u
#define DSP_TX_BUF_OFFSET  0x00000100u /* 0x00200100 .. 0x0020f000 (61,184 B = 15,296 u32) */
#define DSP_TX_BUF_MAX_W   15296u

#define DSP_STATE_IDLE     0u
#define DSP_STATE_RUNNING  1u
#define DSP_STATE_DONE     2u
#define DSP_STATE_TRAPPED  0xdeadbeefu

#define DSP_CMD_IDLE            0u
#define DSP_CMD_BENCH           1u
#define DSP_CMD_PLAY_LOOP       2u
#define DSP_CMD_PLAY_ONCE       3u
#define DSP_CMD_PLAY_RING       4u
#define DSP_CMD_LIVE_NCO        5u
#define DSP_CMD_MOD_FMCW        6u /* Real-time continuous/burst FMCW chirp generator */
#define DSP_CMD_MOD_GFSK        7u /* Real-time GFSK/2-FSK packet modulator */
#define DSP_CMD_MOD_LORA        8u /* Real-time LoRa/CSS (ELRS-compatible) modulator */
#define DSP_CMD_PLAY_RING_I8    9u /* Packed 2x (s8 I, s8 Q) per u32 ring stream (2x BW!) */
#define DSP_CMD_MOD_FM_RING    10u /* Real-time NBFM/WBFM modulator from s16 audio/bb ring */

#ifndef __ASSEMBLER__
#include <stdint.h>

struct dsp_tx_box {
	volatile uint32_t magic;         /* +0x00: 'TXIR' once booted */
	volatile uint32_t state;         /* +0x04: DSP_STATE_* */
	volatile uint32_t cmd;           /* +0x08: DSP_CMD_* written by host/WM */
	volatile uint32_t reg_addr;      /* +0x0c: target TX IQ reg (0x8308fc08 local) */
	volatile uint32_t idle_word;     /* +0x10: word written when idle (0x00000c00) */
	volatile uint32_t period_cycles; /* +0x14: 640 MHz cycles per sample (0=max) */
	volatile uint32_t buf_len;       /* +0x18: samples/bytes/symbols in DTCM buf */
	volatile uint32_t ring_mask;     /* +0x1c: power-of-2 minus 1 (in u32 words) */
	volatile uint32_t head;          /* +0x20: producer word index */
	volatile uint32_t tail;          /* +0x24: consumer word index */
	volatile uint32_t underruns;     /* +0x28: ring underrun counter */
	volatile uint32_t samples_sent;  /* +0x2c: total samples output */

	/* Live IQ & LO Pre-Distortion Calibration (+0x30..+0x3f) */
	volatile int32_t  i_bias;        /* +0x30: signed I DC trim (default 0) */
	volatile int32_t  q_bias;        /* +0x34: signed Q DC trim (default -1024) */
	volatile int32_t  iq_gain_q14;   /* +0x38: Q gain scale in Q14 (16384 = 1.0) */
	volatile int32_t  iq_phase_q14;  /* +0x3c: Q->I phase skew in Q14 (0 = ideal) */

	/* Modulator Parameters (+0x40..+0x6f) */
	volatile uint32_t mod_amp;       /* +0x40: baseband amplitude (0..1023) */
	volatile int32_t  mod_f0_inc;    /* +0x44: start/IF phase_inc (rad * 2^32 / 2pi) */
	volatile int32_t  mod_df_inc;    /* +0x48: FMCW freq step/sample OR FM dev_inc */
	volatile uint32_t mod_param0;    /* +0x4c: FMCW: sweep_len | GFSK: sps | LoRa: sf */
	volatile uint32_t mod_param1;    /* +0x50: FMCW: flags(1=tri) | GFSK: dev_inc | LoRa: bw_sps */
	volatile uint32_t mod_param2;    /* +0x54: GFSK: nbits | LoRa: n_preamble | loop_flag */
	volatile uint32_t mod_param3;    /* +0x58: GFSK: loop | LoRa: sync_word (0x12/0x34) */
	volatile uint32_t mod_sweeps;    /* +0x5c: completed sweeps / packets counter */

	/* Benchmark results (+0x60..+0x77) */
	volatile uint32_t bench_count;     /* +0x60 */
	volatile uint32_t bench_sw_cyc;    /* +0x64 */
	volatile uint32_t bench_buf_cyc;   /* +0x68 */
	volatile uint32_t bench_paced_cyc; /* +0x6c */

	/* Trap diagnostics & heartbeat (+0x70..+0x7f) */
	volatile uint32_t trap_cause;    /* +0x70 */
	volatile uint32_t trap_epc;      /* +0x74 */
	volatile uint32_t trap_tval;     /* +0x78 */
	volatile uint32_t heartbeat;     /* +0x7c */
};
#endif

#endif
