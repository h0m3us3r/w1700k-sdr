// SPDX-License-Identifier: MIT
/*
 * Compact Hann-windowed 256-pt Welch PSD, multi-step flat-passband stitching,
 * and 0.5 dB quantization matching upstream host/spectrum/src/serve.cpp.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "hw/mt7996/iq_format.h"
#include "kiss_fft.h"
#include "spectrum.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const struct spec_band_plan k_band_plans[SPEC_NUM_BANDS] = {
	/* Band 0: 2.4 GHz ISM (2400..2496 MHz) in 1 step @ 160 Msps (inner 60% = zero retunes!) */
	{
		.band = 0,
		.id = "2g4",
		.name = "2.4 GHz",
		.bw_class = 2,
		.filter_mhz = 160,
		.fs_hz = 160e6,
		.start_mhz = 2400.0,
		.stop_mhz = 2496.0,
		.out_bins = 154,
		.n_steps = 1,
		.steps = {
			{ .lo_hz = 2448000000ull, .use_start_mhz = 2400.0, .use_stop_mhz = 2496.0 },
		},
	},
	/* Band 1: 5 GHz UNII-1..4 (5150..5895 MHz) in 4 steps @ 320 Msps (inner ~190 MHz each) */
	{
		.band = 1,
		.id = "5g",
		.name = "5 GHz",
		.bw_class = 3,
		.filter_mhz = 320,
		.fs_hz = 320e6,
		.start_mhz = 5150.0,
		.stop_mhz = 5895.0,
		.out_bins = 300,
		.n_steps = 4,
		.steps = {
			{ .lo_hz = 5245000000ull, .use_start_mhz = 5150.0, .use_stop_mhz = 5340.0 },
			{ .lo_hz = 5435000000ull, .use_start_mhz = 5340.0, .use_stop_mhz = 5530.0 },
			{ .lo_hz = 5625000000ull, .use_start_mhz = 5530.0, .use_stop_mhz = 5720.0 },
			{ .lo_hz = 5805000000ull, .use_start_mhz = 5720.0, .use_stop_mhz = 5895.0 },
		},
	},
	/* Band 2: 6 GHz Wi-Fi 6E/7 (5925..7125 MHz) in 6 alias-free steps @ 320 Msps (inner 200 MHz each) */
	{
		.band = 2,
		.id = "6g",
		.name = "6 GHz",
		.bw_class = 3,
		.filter_mhz = 320,
		.fs_hz = 320e6,
		.start_mhz = 5925.0,
		.stop_mhz = 7125.0,
		.out_bins = 300,
		.n_steps = 6,
		.steps = {
			{ .lo_hz = 6025000000ull, .use_start_mhz = 5925.0, .use_stop_mhz = 6125.0 },
			{ .lo_hz = 6225000000ull, .use_start_mhz = 6125.0, .use_stop_mhz = 6325.0 },
			{ .lo_hz = 6425000000ull, .use_start_mhz = 6325.0, .use_stop_mhz = 6525.0 },
			{ .lo_hz = 6625000000ull, .use_start_mhz = 6525.0, .use_stop_mhz = 6725.0 },
			{ .lo_hz = 6825000000ull, .use_start_mhz = 6725.0, .use_stop_mhz = 6925.0 },
			{ .lo_hz = 7025000000ull, .use_start_mhz = 6925.0, .use_stop_mhz = 7125.0 },
		},
	},
};

const struct spec_band_plan *spec_band_plan(uint32_t band)
{
	return band < SPEC_NUM_BANDS ? &k_band_plans[band] : NULL;
}

struct spec_dsp {
	kiss_fft_cfg fft;
	float win[SPEC_FFT_N];
	float full_scale_inv;
	kiss_fft_cpx in[SPEC_FFT_N];
	kiss_fft_cpx out[SPEC_FFT_N];
};

struct spec_dsp *spec_dsp_new(void)
{
	struct spec_dsp *d = calloc(1, sizeof(*d));
	double wsum = 0.0;

	if (!d)
		return NULL;
	d->fft = kiss_fft_alloc(SPEC_FFT_N, 0, NULL, NULL);
	if (!d->fft) {
		free(d);
		return NULL;
	}
	for (uint32_t i = 0; i < SPEC_FFT_N; i++) {
		double w = 0.5 * (1.0 - cos(2.0 * M_PI * (double)i / (double)SPEC_FFT_N));

		d->win[i] = (float)w;
		wsum += w;
	}
	/* Full-scale complex tone of amplitude MT7996_IQ_MAX (8191) yields power = (8191 * wsum)^2. */
	double fs_amp = (double)MT7996_IQ_MAX * wsum;

	d->full_scale_inv = (float)(1.0 / (fs_amp * fs_amp));
	return d;
}

void spec_dsp_free(struct spec_dsp *d)
{
	if (!d)
		return;
	free(d->fft);
	free(d);
}

void spec_dsp_psd(struct spec_dsp *d, const uint32_t *words, uint32_t n_words, float out_db[SPEC_FFT_N])
{
	float acc[SPEC_FFT_N];
	uint32_t blocks = n_words / SPEC_FFT_N;

	if (!blocks) {
		for (uint32_t k = 0; k < SPEC_FFT_N; k++)
			out_db[k] = SPEC_MIN_DB;
		return;
	}
	memset(acc, 0, sizeof(acc));
	for (uint32_t b = 0; b < blocks; b++) {
		const uint32_t *p = words + b * SPEC_FFT_N;
		float mi = 0.0f, mq = 0.0f;

		for (uint32_t i = 0; i < SPEC_FFT_N; i++) {
			mi += (float)MT7996_IQ_GET_I(p[i]);
			mq += (float)MT7996_IQ_GET_Q(p[i]);
		}
		mi /= (float)SPEC_FFT_N;
		mq /= (float)SPEC_FFT_N;
		for (uint32_t i = 0; i < SPEC_FFT_N; i++) {
			float w = d->win[i];

			d->in[i].r = ((float)MT7996_IQ_GET_I(p[i]) - mi) * w;
			d->in[i].i = ((float)MT7996_IQ_GET_Q(p[i]) - mq) * w;
		}
		kiss_fft(d->fft, d->in, d->out);
		for (uint32_t k = 0; k < SPEC_FFT_N; k++) {
			uint32_t dst = (k + SPEC_FFT_N / 2u) & (SPEC_FFT_N - 1u);
			float re = d->out[k].r, im = d->out[k].i;

			acc[dst] += re * re + im * im;
		}
	}
	float scale = d->full_scale_inv / (float)blocks;

	for (uint32_t k = 0; k < SPEC_FFT_N; k++) {
		float pwr = acc[k] * scale;

		out_db[k] = pwr > 1e-12f ? 10.0f * log10f(pwr) : SPEC_MIN_DB;
		if (out_db[k] < SPEC_MIN_DB)
			out_db[k] = SPEC_MIN_DB;
		else if (out_db[k] > 0.0f)
			out_db[k] = 0.0f;
	}
	/* Interpolate single DC bin (index SPEC_FFT_N/2) from neighbors so LO feedthrough
	 * does not draw vertical stripes at every stitch center. */
	uint32_t dc = SPEC_FFT_N / 2u;

	out_db[dc] = 0.5f * (out_db[dc - 1u] + out_db[dc + 1u]);
}

void spec_dsp_stitch_step(const struct spec_band_plan *plan, const struct spec_step *step,
			  const float step_db[SPEC_FFT_N], float *band_db)
{
	double lo_mhz = (double)step->lo_hz * 1e-6;
	double fs_mhz = plan->fs_hz * 1e-6;
	double bin_mhz = fs_mhz / (double)SPEC_FFT_N;
	double out_span = plan->stop_mhz - plan->start_mhz;
	double out_bin_mhz = out_span / (double)plan->out_bins;

	for (uint32_t k = 0; k < SPEC_FFT_N; k++) {
		double f_mhz = lo_mhz - 0.5 * fs_mhz + ((double)k + 0.5) * bin_mhz;

		if (f_mhz < step->use_start_mhz || f_mhz >= step->use_stop_mhz)
			continue;
		double pos = (f_mhz - plan->start_mhz) / out_bin_mhz;
		int idx = (int)floor(pos);

		if (idx < 0 || (uint32_t)idx >= plan->out_bins)
			continue;
		if (step_db[k] > band_db[idx])
			band_db[idx] = step_db[k];
	}
}

static int cmp_float(const void *a, const void *b)
{
	float fa = *(const float *)a, fb = *(const float *)b;

	return (fa > fb) - (fa < fb);
}

void spec_dsp_finalize(const struct spec_band_plan *plan, const float *band_db,
		       uint64_t seq, uint64_t ts_ms, float sweep_ms, struct spec_frame *out)
{
	float sorted[SPEC_MAX_BINS];
	float filled[SPEC_MAX_BINS];
	uint32_t n = plan->out_bins;
	float peak = SPEC_MIN_DB;

	if (n > SPEC_MAX_BINS)
		n = SPEC_MAX_BINS;
	/* Fill any sparse gap bin from nearest valid neighbor so no holes appear. */
	for (uint32_t i = 0; i < n; i++)
		filled[i] = band_db[i];
	for (uint32_t i = 0; i < n; i++) {
		if (filled[i] > SPEC_MIN_DB + 0.01f)
			continue;
		float left = (i > 0) ? filled[i - 1u] : SPEC_MIN_DB;
		float right = (i + 1u < n) ? filled[i + 1u] : SPEC_MIN_DB;

		if (left > SPEC_MIN_DB + 0.01f && right > SPEC_MIN_DB + 0.01f)
			filled[i] = 0.5f * (left + right);
		else if (left > SPEC_MIN_DB + 0.01f)
			filled[i] = left;
		else if (right > SPEC_MIN_DB + 0.01f)
			filled[i] = right;
		else
			filled[i] = SPEC_MIN_DB;
	}
	for (uint32_t i = 0; i < n; i++) {
		float v = filled[i];

		if (v < SPEC_MIN_DB)
			v = SPEC_MIN_DB;
		else if (v > 0.0f)
			v = 0.0f;
		sorted[i] = v;
		if (v > peak)
			peak = v;
		int q = (int)lrintf((v - SPEC_MIN_DB) / SPEC_STEP_DB);

		if (q < 0)
			q = 0;
		else if (q > (int)SPEC_MAX_Q)
			q = (int)SPEC_MAX_Q;
		out->q[i] = (uint8_t)q;
	}
	qsort(sorted, n, sizeof(float), cmp_float);
	/* 15th percentile as robust noise floor (mirrors occ.c's 1/8th lowest bin). */
	float floor_db = n ? sorted[n / 7u] : SPEC_MIN_DB;
	uint32_t busy = 0;
	float thr = floor_db + 6.0f;

	for (uint32_t i = 0; i < n; i++) {
		if (filled[i] > thr)
			busy++;
	}
	out->band = plan->band;
	out->seq = seq;
	out->ts_ms = ts_ms;
	out->start_mhz = plan->start_mhz;
	out->stop_mhz = plan->stop_mhz;
	out->bins = n;
	out->peak_db = peak;
	out->floor_db = floor_db;
	out->occ_pct = n ? (100.0f * (float)busy / (float)n) : 0.0f;
	out->sweep_ms = sweep_ms;
}
