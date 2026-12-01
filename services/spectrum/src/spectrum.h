/* SPDX-License-Identifier: MIT */
/*
 * On-unit low-CPU multi-band spectrum analyzer & waterfall service (w1700k-specd).
 *
 * Uses locked-WM one-shot ICAP0 SYSRAM window captures (0x00464000, identical to
 * tools/dsp/capture.py and permitted by firmware/stream/guard.h) instead of continuous
 * WFDMA streaming — eliminating busy-polling on the AN7581 ARM cores.
 *
 * The capture backend (spec_capture.c) is isolated behind spec_backend_ops so it can
 * later drop in firmware-side multi-band DSP0/1/2 occupancy snapshots when upstream
 * adds them, with zero changes to the sweeper, HTTP/SSE server, or SPA.
 */
#ifndef W1700K_SPECTRUM_H
#define W1700K_SPECTRUM_H

#include <stddef.h>
#include <stdint.h>

#define SPEC_FFT_N          256u
#define SPEC_MAX_AVG        4u
#define SPEC_MAX_SAMPLES    (SPEC_FFT_N * SPEC_MAX_AVG) /* 1024 samples (fits in 0x00464000 page) */
#define SPEC_MAX_BINS       320u
#define SPEC_NUM_BANDS      3u
#define SPEC_MAX_STEPS      8u

/* Quantization matches upstream host/spectrum/src/serve.cpp (kStepDb = 0.5 dB). */
#define SPEC_MIN_DB         (-120.0f)
#define SPEC_STEP_DB        0.5f
#define SPEC_MAX_Q          240u

#define SPEC_BAND_MASK_2G4  (1u << 0)
#define SPEC_BAND_MASK_5G   (1u << 1)
#define SPEC_BAND_MASK_6G   (1u << 2)
#define SPEC_BAND_MASK_ALL  (SPEC_BAND_MASK_2G4 | SPEC_BAND_MASK_5G | SPEC_BAND_MASK_6G)

struct spec_step {
	uint64_t lo_hz;
	double use_start_mhz;
	double use_stop_mhz;
};

struct spec_band_plan {
	uint32_t band;
	const char *id;
	const char *name;
	uint32_t bw_class;      /* 2 = 160 Msps, 3 = 320 Msps */
	uint32_t filter_mhz;    /* 160 or 320 MHz */
	double fs_hz;           /* 160e6 or 320e6 */
	double start_mhz;
	double stop_mhz;
	uint32_t out_bins;      /* <= SPEC_MAX_BINS */
	uint32_t n_steps;
	struct spec_step steps[SPEC_MAX_STEPS];
};

struct spec_frame {
	uint32_t band;
	uint64_t seq;
	uint64_t ts_ms;
	double start_mhz;
	double stop_mhz;
	uint32_t bins;
	uint8_t q[SPEC_MAX_BINS]; /* dBFS = SPEC_MIN_DB + SPEC_STEP_DB * q[i] */
	float peak_db;
	float floor_db;
	float occ_pct;            /* % of bins > floor_db + 6 dB */
	float sweep_ms;
};

struct spec_gain {
	int agc;                  /* 1 = hardware AGC, 0 = manual LNA/LPF */
	int lna;                  /* 0..4 */
	int lpf;                  /* 0..9 */
};

struct spec_config {
	uint32_t bands_mask;      /* bit0=2.4G, bit1=5G, bit2=6G */
	int rate_hz;              /* 1, 2, 5, or 10 */
	int avg_blocks;           /* 1, 2, or 4 (x 256 samples/step) */
	int paused;               /* 0 = active, 1 = paused */
	struct spec_gain gain;
};

struct spec_stats {
	uint64_t sweeps_total;
	uint64_t sweeps_band[SPEC_NUM_BANDS];
	uint64_t capture_errors;
	uint64_t retunes;
	double last_sweep_ms;
	double avg_sweep_ms;
	int active_viewers;
};

/* Static band plans (2.4 GHz, 5 GHz, 6 GHz). */
const struct spec_band_plan *spec_band_plan(uint32_t band);

/* ---- DSP (spec_dsp.c) ------------------------------------------------------------------------ */
struct spec_dsp;

struct spec_dsp *spec_dsp_new(void);
void spec_dsp_free(struct spec_dsp *d);

/* Compute averaged 256-bin dBFS spectrum (shifted: bin 0 = -fs/2, bin 128 = DC) from raw MT7996
 * 14-bit IQ words (I in [29:16], Q in [13:0]). DC bin is interpolated from neighbors. */
void spec_dsp_psd(struct spec_dsp *d, const uint32_t *words, uint32_t n_words, float out_db[SPEC_FFT_N]);

/* Stitch a step's 256-bin PSD into a band frame's output bin array (max-hold per display bin). */
void spec_dsp_stitch_step(const struct spec_band_plan *plan, const struct spec_step *step,
			  const float step_db[SPEC_FFT_N], float *band_db);

/* Finalize band_db[0..plan->out_bins-1] into quantized spec_frame + peak/floor/occupancy stats. */
void spec_dsp_finalize(const struct spec_band_plan *plan, const float *band_db,
		       uint64_t seq, uint64_t ts_ms, float sweep_ms, struct spec_frame *out);

/* ---- Capture backend (spec_capture.c) -------------------------------------------------------- */
struct radio_io;

struct spec_capture {
	const struct radio_io *io; /* NULL in --demo mode */
	int demo;
	uint32_t cur_band;
	uint64_t cur_lo[SPEC_NUM_BANDS];
	int gain_applied;
	struct spec_gain cur_gain;
	uint32_t rng_state;
	uint64_t demo_tick;
	uint64_t retunes;
};

void spec_capture_init(struct spec_capture *cap, const struct radio_io *io, int demo);
int spec_capture_set_gain(struct spec_capture *cap, struct spec_gain gain, char *err, size_t err_cap);
int spec_capture_step(struct spec_capture *cap, uint32_t band, uint64_t lo_hz, double fs_hz,
		      uint32_t n_words, uint32_t *out_words, char *err, size_t err_cap);

/* ---- HTTP / SSE server (spec_http.c) --------------------------------------------------------- */
struct spec_http;

typedef int (*spec_control_cb)(void *ctx, const char *body, char *resp, size_t resp_cap);
typedef int (*spec_status_cb)(void *ctx, char *buf, size_t cap);

struct spec_http *spec_http_new(const char *listen_ip, int port,
				spec_status_cb on_status, spec_control_cb on_control, void *cb_ctx);
void spec_http_free(struct spec_http *s);
int spec_http_poll(struct spec_http *s, int timeout_ms);
void spec_http_broadcast_frame(struct spec_http *s, const struct spec_frame *f);
int spec_http_client_count(const struct spec_http *s);
int spec_http_bound_port(const struct spec_http *s);

#endif
