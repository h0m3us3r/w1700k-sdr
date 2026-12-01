// SPDX-License-Identifier: MIT
/*
 * Multi-resolution Hann-windowed Welch PSD (256 / 512 / 1024 / 2048-pt),
 * optional 50% overlap, multi-core FFT worker pool (1..4 threads),
 * multi-step flat-passband stitching, and 0.5 dB quantization matching
 * upstream host/spectrum/src/serve.cpp.
 */
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "hw/mt7996/iq_format.h"
#include "kiss_fft.h"
#include "spectrum.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SPEC_FFT_SLOTS 4u

static const uint32_t k_fft_sizes[SPEC_FFT_SLOTS] = { 256u, 512u, 1024u, 2048u };

/* 7-level performance ladder:
 *   1 (Eco)  == original low-CPU default (256-pt FFT, 5 Hz, 2x avg, 154/300/300 bins, 1 worker)
 *   7 (Max)  == uncapped sweep rate, 2048-pt FFT, 50% Welch overlap, 1200 bins/band, 4 workers. */
static const struct spec_perf_profile k_perf_profiles[SPEC_PERF_MAX] = {
	{
		.level = 1, .name = "Eco",
		.fft_n = 256u, .default_rate_hz = 5, .default_avg = 2,
		.overlap = 0, .workers = 1u, .poll_us = 150u, .settle_us = 400u,
		.out_bins = { 154u, 300u, 300u },
	},
	{
		.level = 2, .name = "Light",
		.fft_n = 256u, .default_rate_hz = 8, .default_avg = 4,
		.overlap = 0, .workers = 1u, .poll_us = 80u, .settle_us = 350u,
		.out_bins = { 154u, 300u, 300u },
	},
	{
		.level = 3, .name = "Balanced",
		.fft_n = 512u, .default_rate_hz = 12, .default_avg = 2,
		.overlap = 1, .workers = 2u, .poll_us = 40u, .settle_us = 320u,
		.out_bins = { 308u, 600u, 600u },
	},
	{
		.level = 4, .name = "Detailed",
		.fft_n = 512u, .default_rate_hz = 18, .default_avg = 4,
		.overlap = 1, .workers = 2u, .poll_us = 0u, .settle_us = 300u,
		.out_bins = { 308u, 600u, 600u },
	},
	{
		.level = 5, .name = "High",
		.fft_n = 1024u, .default_rate_hz = 28, .default_avg = 1,
		.overlap = 1, .workers = 3u, .poll_us = 0u, .settle_us = 280u,
		.out_bins = { 614u, 900u, 900u },
	},
	{
		.level = 6, .name = "Ultra",
		.fft_n = 1024u, .default_rate_hz = 40, .default_avg = 2,
		.overlap = 1, .workers = 3u, .poll_us = 0u, .settle_us = 250u,
		.out_bins = { 614u, 900u, 900u },
	},
	{
		.level = 7, .name = "Max",
		.fft_n = 2048u, .default_rate_hz = 0, .default_avg = 1,
		.overlap = 1, .workers = 4u, .poll_us = 0u, .settle_us = 250u,
		.out_bins = { 1200u, 1200u, 1200u },
	},
};

const struct spec_perf_profile *spec_perf_profile(int level)
{
	if (level < SPEC_PERF_MIN)
		level = SPEC_PERF_MIN;
	else if (level > SPEC_PERF_MAX)
		level = SPEC_PERF_MAX;
	return &k_perf_profiles[level - 1];
}

uint32_t spec_band_out_bins(uint32_t band, int perf)
{
	if (band >= SPEC_NUM_BANDS)
		return 0u;
	return spec_perf_profile(perf)->out_bins[band];
}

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

struct dsp_worker_buf {
	kiss_fft_cpx in[SPEC_FFT_MAX_N];
	kiss_fft_cpx out[SPEC_FFT_MAX_N];
	float acc[SPEC_FFT_MAX_N];
};

struct dsp_job {
	const uint32_t *words;
	uint32_t fft_n;
	uint32_t slot;
	uint32_t hop;
	uint32_t n_segs;
	uint32_t active_workers;
};

struct spec_dsp {
	kiss_fft_cfg fft[SPEC_FFT_SLOTS];
	float win[SPEC_FFT_SLOTS][SPEC_FFT_MAX_N];
	float full_scale_inv[SPEC_FFT_SLOTS];
	struct dsp_worker_buf wbuf[SPEC_MAX_WORKERS];
	float sorted[SPEC_MAX_BINS];
	float filled[SPEC_MAX_BINS];

	pthread_mutex_t mu;
	pthread_cond_t cv_go;
	pthread_cond_t cv_done;
	pthread_t thr[SPEC_MAX_WORKERS - 1u];
	int thr_started;
	int stop;
	uint64_t job_gen;
	uint32_t pending;
	struct dsp_job job;
};

static int fft_slot_for(uint32_t fft_n)
{
	for (uint32_t s = 0; s < SPEC_FFT_SLOTS; s++) {
		if (k_fft_sizes[s] == fft_n)
			return (int)s;
	}
	return 0;
}

static void run_worker_slice(struct spec_dsp *d, uint32_t wid)
{
	const struct dsp_job *j = &d->job;
	uint32_t fft_n = j->fft_n;
	uint32_t slot = j->slot;
	uint32_t hop = j->hop;
	uint32_t n_segs = j->n_segs;
	uint32_t nw = j->active_workers;
	uint32_t s0 = (n_segs * wid) / nw;
	uint32_t s1 = (n_segs * (wid + 1u)) / nw;
	struct dsp_worker_buf *wb = &d->wbuf[wid];
	const float *win = d->win[slot];
	kiss_fft_cfg cfg = d->fft[slot];
	uint32_t half = fft_n >> 1;
	uint32_t mask = fft_n - 1u;

	memset(wb->acc, 0, fft_n * sizeof(float));
	for (uint32_t s = s0; s < s1; s++) {
		const uint32_t *p = j->words + s * hop;
		float mi = 0.0f, mq = 0.0f;

		for (uint32_t i = 0; i < fft_n; i++) {
			mi += (float)MT7996_IQ_GET_I(p[i]);
			mq += (float)MT7996_IQ_GET_Q(p[i]);
		}
		float inv_n = 1.0f / (float)fft_n;

		mi *= inv_n;
		mq *= inv_n;
		for (uint32_t i = 0; i < fft_n; i++) {
			float w = win[i];

			wb->in[i].r = ((float)MT7996_IQ_GET_I(p[i]) - mi) * w;
			wb->in[i].i = ((float)MT7996_IQ_GET_Q(p[i]) - mq) * w;
		}
		kiss_fft(cfg, wb->in, wb->out);
		for (uint32_t k = 0; k < fft_n; k++) {
			uint32_t dst = (k + half) & mask;
			float re = wb->out[k].r, im = wb->out[k].i;

			wb->acc[dst] += re * re + im * im;
		}
	}
}

struct worker_arg {
	struct spec_dsp *d;
	uint32_t wid;
};

static void *worker_main(void *arg)
{
	struct worker_arg wa = *(struct worker_arg *)arg;
	struct spec_dsp *d = wa.d;
	uint32_t wid = wa.wid;
	uint64_t seen_gen = 0;

	free(arg);
	pthread_mutex_lock(&d->mu);
	for (;;) {
		while (!d->stop && (d->job_gen == seen_gen || wid >= d->job.active_workers))
			pthread_cond_wait(&d->cv_go, &d->mu);
		if (d->stop)
			break;
		seen_gen = d->job_gen;
		pthread_mutex_unlock(&d->mu);

		run_worker_slice(d, wid);

		pthread_mutex_lock(&d->mu);
		if (--d->pending == 0u)
			pthread_cond_signal(&d->cv_done);
	}
	pthread_mutex_unlock(&d->mu);
	return NULL;
}

struct spec_dsp *spec_dsp_new(void)
{
	struct spec_dsp *d = calloc(1, sizeof(*d));

	if (!d)
		return NULL;
	pthread_mutex_init(&d->mu, NULL);
	pthread_cond_init(&d->cv_go, NULL);
	pthread_cond_init(&d->cv_done, NULL);

	for (uint32_t s = 0; s < SPEC_FFT_SLOTS; s++) {
		uint32_t n = k_fft_sizes[s];
		double wsum = 0.0;

		d->fft[s] = kiss_fft_alloc((int)n, 0, NULL, NULL);
		if (!d->fft[s]) {
			spec_dsp_free(d);
			return NULL;
		}
		for (uint32_t i = 0; i < n; i++) {
			double w = 0.5 * (1.0 - cos(2.0 * M_PI * (double)i / (double)n));

			d->win[s][i] = (float)w;
			wsum += w;
		}
		/* Full-scale complex tone of amplitude MT7996_IQ_MAX (8191) yields power = (8191 * wsum)^2. */
		double fs_amp = (double)MT7996_IQ_MAX * wsum;

		d->full_scale_inv[s] = (float)(1.0 / (fs_amp * fs_amp));
	}

	/* Spawn persistent helper threads (sleep at 0% CPU when workers <= 1 or idle). */
	for (uint32_t i = 0; i < SPEC_MAX_WORKERS - 1u; i++) {
		struct worker_arg *wa = malloc(sizeof(*wa));

		if (!wa)
			break;
		wa->d = d;
		wa->wid = i + 1u;
		if (pthread_create(&d->thr[i], NULL, worker_main, wa) != 0) {
			free(wa);
			break;
		}
		d->thr_started++;
	}
	return d;
}

void spec_dsp_free(struct spec_dsp *d)
{
	if (!d)
		return;
	if (d->thr_started > 0) {
		pthread_mutex_lock(&d->mu);
		d->stop = 1;
		pthread_cond_broadcast(&d->cv_go);
		pthread_mutex_unlock(&d->mu);
		for (int i = 0; i < d->thr_started; i++)
			pthread_join(d->thr[i], NULL);
	}
	for (uint32_t s = 0; s < SPEC_FFT_SLOTS; s++)
		free(d->fft[s]);
	pthread_cond_destroy(&d->cv_done);
	pthread_cond_destroy(&d->cv_go);
	pthread_mutex_destroy(&d->mu);
	free(d);
}

void spec_dsp_psd(struct spec_dsp *d, const uint32_t *words, uint32_t n_words,
		  uint32_t fft_n, int overlap, uint32_t workers, float *out_db)
{
	int slot = fft_slot_for(fft_n);

	fft_n = k_fft_sizes[slot];
	if (n_words < fft_n) {
		for (uint32_t k = 0; k < fft_n; k++)
			out_db[k] = SPEC_MIN_DB;
		return;
	}
	uint32_t hop = overlap ? (fft_n >> 1) : fft_n;
	uint32_t n_segs = 1u + (n_words - fft_n) / hop;
	uint32_t max_w = (uint32_t)(d->thr_started + 1);
	uint32_t active_w = workers;

	if (active_w < 1u)
		active_w = 1u;
	if (active_w > max_w)
		active_w = max_w;
	if (active_w > n_segs)
		active_w = n_segs;

	d->job.words = words;
	d->job.fft_n = fft_n;
	d->job.slot = (uint32_t)slot;
	d->job.hop = hop;
	d->job.n_segs = n_segs;
	d->job.active_workers = active_w;

	if (active_w > 1u) {
		pthread_mutex_lock(&d->mu);
		d->pending = active_w - 1u;
		d->job_gen++;
		pthread_cond_broadcast(&d->cv_go);
		pthread_mutex_unlock(&d->mu);

		run_worker_slice(d, 0u);

		pthread_mutex_lock(&d->mu);
		while (d->pending > 0u)
			pthread_cond_wait(&d->cv_done, &d->mu);
		pthread_mutex_unlock(&d->mu);

		float *acc0 = d->wbuf[0].acc;

		for (uint32_t w = 1u; w < active_w; w++) {
			const float *accw = d->wbuf[w].acc;

			for (uint32_t k = 0; k < fft_n; k++)
				acc0[k] += accw[k];
		}
	} else {
		run_worker_slice(d, 0u);
	}

	const float *acc = d->wbuf[0].acc;
	float scale = d->full_scale_inv[slot] / (float)n_segs;

	for (uint32_t k = 0; k < fft_n; k++) {
		float pwr = acc[k] * scale;

		out_db[k] = pwr > 1e-12f ? 10.0f * log10f(pwr) : SPEC_MIN_DB;
		if (out_db[k] < SPEC_MIN_DB)
			out_db[k] = SPEC_MIN_DB;
		else if (out_db[k] > 0.0f)
			out_db[k] = 0.0f;
	}
	/* Interpolate single DC bin (index fft_n/2) from neighbors so LO feedthrough
	 * does not draw vertical stripes at every stitch center. */
	uint32_t dc = fft_n >> 1;

	out_db[dc] = 0.5f * (out_db[dc - 1u] + out_db[dc + 1u]);
}

void spec_dsp_psd_slot(struct spec_dsp *d, uint32_t wid, const uint32_t *words, uint32_t n_words,
		       uint32_t fft_n, int overlap, float *out_db)
{
	int slot = fft_slot_for(fft_n);

	fft_n = k_fft_sizes[slot];
	if (wid >= SPEC_MAX_WORKERS)
		wid = 0u;
	if (n_words < fft_n) {
		for (uint32_t k = 0; k < fft_n; k++)
			out_db[k] = SPEC_MIN_DB;
		return;
	}
	uint32_t hop = overlap ? (fft_n >> 1) : fft_n;
	uint32_t n_segs = 1u + (n_words - fft_n) / hop;
	struct dsp_worker_buf *wb = &d->wbuf[wid];
	const float *win = d->win[slot];
	kiss_fft_cfg cfg = d->fft[slot];
	uint32_t half = fft_n >> 1;
	uint32_t mask = fft_n - 1u;
	float inv_n = 1.0f / (float)fft_n;

	memset(wb->acc, 0, fft_n * sizeof(float));
	for (uint32_t s = 0; s < n_segs; s++) {
		const uint32_t *p = words + s * hop;
		float mi = 0.0f, mq = 0.0f;

		for (uint32_t i = 0; i < fft_n; i++) {
			mi += (float)MT7996_IQ_GET_I(p[i]);
			mq += (float)MT7996_IQ_GET_Q(p[i]);
		}
		mi *= inv_n;
		mq *= inv_n;
		for (uint32_t i = 0; i < fft_n; i++) {
			float w = win[i];

			wb->in[i].r = ((float)MT7996_IQ_GET_I(p[i]) - mi) * w;
			wb->in[i].i = ((float)MT7996_IQ_GET_Q(p[i]) - mq) * w;
		}
		kiss_fft(cfg, wb->in, wb->out);
		for (uint32_t k = 0; k < fft_n; k++) {
			uint32_t dst = (k + half) & mask;
			float re = wb->out[k].r, im = wb->out[k].i;

			wb->acc[dst] += re * re + im * im;
		}
	}

	float scale = d->full_scale_inv[slot] / (float)n_segs;

	for (uint32_t k = 0; k < fft_n; k++) {
		float pwr = wb->acc[k] * scale;

		out_db[k] = pwr > 1e-12f ? 10.0f * log10f(pwr) : SPEC_MIN_DB;
		if (out_db[k] < SPEC_MIN_DB)
			out_db[k] = SPEC_MIN_DB;
		else if (out_db[k] > 0.0f)
			out_db[k] = 0.0f;
	}
	out_db[half] = 0.5f * (out_db[half - 1u] + out_db[half + 1u]);
}

void spec_dsp_stitch_step(const struct spec_band_plan *plan, const struct spec_step *step,
			  uint32_t fft_n, uint32_t out_bins, const float *step_db, float *band_db)
{
	double lo_mhz = (double)step->lo_hz * 1e-6;
	double fs_mhz = plan->fs_hz * 1e-6;
	double bin_mhz = fs_mhz / (double)fft_n;
	double out_span = plan->stop_mhz - plan->start_mhz;
	double out_bin_mhz = out_span / (double)out_bins;

	for (uint32_t k = 0; k < fft_n; k++) {
		double f_mhz = lo_mhz - 0.5 * fs_mhz + ((double)k + 0.5) * bin_mhz;

		if (f_mhz < step->use_start_mhz || f_mhz >= step->use_stop_mhz)
			continue;
		double pos = (f_mhz - plan->start_mhz) / out_bin_mhz;
		int idx = (int)floor(pos);

		if (idx < 0 || (uint32_t)idx >= out_bins)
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

void spec_dsp_finalize_buf(const struct spec_band_plan *plan, uint32_t out_bins, uint32_t fft_n,
			   int perf, const float *band_db, float *sorted, float *filled,
			   uint64_t seq, uint64_t ts_ms, float sweep_ms, struct spec_frame *out)
{
	uint32_t n = out_bins;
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
	out->fft_n = fft_n;
	out->perf = perf;
	out->peak_db = peak;
	out->floor_db = floor_db;
	out->occ_pct = n ? (100.0f * (float)busy / (float)n) : 0.0f;
	out->sweep_ms = sweep_ms;
}

void spec_dsp_finalize(struct spec_dsp *d, const struct spec_band_plan *plan,
		       uint32_t out_bins, uint32_t fft_n, int perf, const float *band_db,
		       uint64_t seq, uint64_t ts_ms, float sweep_ms, struct spec_frame *out)
{
	spec_dsp_finalize_buf(plan, out_bins, fft_n, perf, band_db,
			      d->sorted, d->filled, seq, ts_ms, sweep_ms, out);
}
