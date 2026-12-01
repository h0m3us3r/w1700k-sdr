// SPDX-License-Identifier: MIT
/* Multi-worker DJI OcuSync DroneID pipeline (droneid.h).
 *
 * Detector thread scans raw IQ slices for ~10 MHz / 550-750 us DroneID bursts
 * (and classifies narrowband C2 vs wideband downlink RF activity). Worker threads
 * run Stage 1b DDC + Lanczos-3 resampling to 15.36 Msps, verify Welch PSD BW, run
 * Stage 2 ZC147/ZC600 sync + OFDM + QPSK + Gold + fast/Turbo FEC + DUML CRC-16,
 * deduplicate, fold into the aircraft tracker, and emit JSON SSE events.
 */
#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "droneid.h"

#define THREAD_STACK_BYTES (1u << 20)	/* explicit 1 MiB stack for musl safety */

#define BURST_QUEUE 256
#define WORKER_MAX 8
#define DDC_PAD_US 60.0
#define WORKER_MAX_OUT 16384		/* > 1.06 ms at 15.36 Msps */
#define DEDUP_SLOTS 32
#define DEDUP_WINDOW_NS 200000000ull	/* 200 ms */
#define FIX_LOG 32
#define FULL_SCALE_PWR (8192.0 * 8192.0)

struct job {
	struct did_burst b;
	float dc_i, dc_q;
};

struct dedup_entry {
	uint64_t t_ns;
	uint16_t seq_num;
	char serial[17];
};

struct fix_entry {
	int64_t at;
	struct gps_fix fix;
};

struct gain_entry {
	int64_t at;
	float less_db;
};

struct worker {
	struct did_pipe *p;
	pthread_t thread;
	int created;
	struct did_ddc *ddc;
	struct did_ofdm *ofdm;
	cf *iq;
};

struct did_pipe {
	struct did_pipe_cfg cfg;
	struct did_ring_view view;
	did_event_fn on_event;
	void *cb_ctx;

	struct did_detect *det;
	struct did_tracker *trk;
	atomic_int turbo_iters;

	pthread_mutex_t q_lock;
	pthread_cond_t q_cv;
	struct job queue[BURST_QUEUE];
	int q_head, q_tail, q_count;
	atomic_int quit;
	int draining, det_created, running, ever_started;
	uint64_t start_seq;
	_Atomic uint64_t drain_upto;
	pthread_t det_thread;
	struct worker workers[WORKER_MAX];

	pthread_mutex_t dedup_lock;
	struct dedup_entry dedup[DEDUP_SLOTS];
	int dedup_pos;

	pthread_mutex_t meta_lock;
	uint64_t epoch_ns;
	int64_t epoch_sample;
	int clock_set;
	struct gps_clock clock;
	struct fix_entry fixes[FIX_LOG];
	int n_fixes;
	struct gain_entry gains[DID_GAINS];
	int n_gains;
	float top_floor;		/* full-gain per-burst noise floor reference (less_db == 0) */

	_Atomic uint64_t slices, slices_lost;
	_Atomic uint64_t bursts, bursts_dropped, bursts_lapped;
	_Atomic uint64_t bw_rejected, zc_missed, crc_failed;
	_Atomic uint64_t packets, fast_decodes, turbo_decodes, duplicates;
	_Atomic uint64_t located, clock_sets;
	_Atomic int64_t newest_sample, last_pkt_sample;
};

static double pwr_to_dbfs(double pwr)
{
	if (pwr <= 1e-12)
		return -120.0;
	return 10.0 * log10(pwr / FULL_SCALE_PWR);
}

static float gain_at_locked(const struct did_pipe *p, int64_t sample)
{
	float less = 0.0f;

	for (int i = 0; i < p->n_gains; i++) {
		if (p->gains[i].at <= sample)
			less = p->gains[i].less_db;
	}
	return less;
}

static int fix_at_locked(const struct did_pipe *p, int64_t sample, struct gps_fix *out)
{
	const int64_t max_age = (int64_t)llround(DID_FIX_KEEPS_S * p->cfg.fs);
	int best = -1;

	for (int i = 0; i < p->n_fixes; i++) {
		if (p->fixes[i].at <= sample && sample - p->fixes[i].at <= max_age)
			best = i;
	}
	if (best < 0)
		return 0;
	*out = p->fixes[best].fix;
	return 1;
}

uint64_t did_pipe_time_ns(struct did_pipe *p, int64_t sample)
{
	pthread_mutex_lock(&p->meta_lock);
	uint64_t epoch = p->epoch_ns;
	int64_t base = p->epoch_sample;
	pthread_mutex_unlock(&p->meta_lock);

	double dt_s = (double)(sample - base) / p->cfg.fs;
	int64_t delta_ns = (int64_t)llround(dt_s * 1e9);

	if (delta_ns < 0 && (uint64_t)(-delta_ns) > epoch)
		return 0ull;
	return epoch + (uint64_t)delta_ns;
}

static int is_duplicate(struct did_pipe *p, const struct did_packet *pkt, uint64_t t_ns)
{
	int dup = 0;

	pthread_mutex_lock(&p->dedup_lock);
	for (int i = 0; i < DEDUP_SLOTS; i++) {
		const struct dedup_entry *e = &p->dedup[i];

		if (!e->serial[0] && !e->seq_num && !e->t_ns)
			continue;
		uint64_t dt = t_ns >= e->t_ns ? t_ns - e->t_ns : e->t_ns - t_ns;

		if (dt <= DEDUP_WINDOW_NS && e->seq_num == pkt->seq_num &&
		    strcmp(e->serial, pkt->serial) == 0) {
			dup = 1;
			break;
		}
	}
	if (!dup) {
		struct dedup_entry *e = &p->dedup[p->dedup_pos];

		p->dedup_pos = (p->dedup_pos + 1) % DEDUP_SLOTS;
		e->t_ns = t_ns;
		e->seq_num = pkt->seq_num;
		snprintf(e->serial, sizeof(e->serial), "%s", pkt->serial);
	}
	pthread_mutex_unlock(&p->dedup_lock);
	return dup;
}

static void process_job(struct worker *w, const struct job *j)
{
	struct did_pipe *p = w->p;
	int64_t pad = (int64_t)llround(DDC_PAD_US * 1e-6 * p->cfg.fs);
	int64_t first = j->b.first > pad ? j->b.first - pad : 0;
	int64_t last = j->b.last + pad;
	int64_t out_start = 0;
	double coarse_cfo = 0.0, measured_bw = 0.0;
	int nsamp = did_ddc_extract(w->ddc, j->b.center_hz, first, last, j->dc_i, j->dc_q,
				    w->iq, WORKER_MAX_OUT, &out_start, &coarse_cfo, &measured_bw);

	if (did_ddc_lapped(w->ddc)) {
		atomic_fetch_add(&p->bursts_lapped, 1);
		return;
	}
	if (nsamp < DID_FRAME8_SAMPLES)
		return;

	/* Verify Stage 1 Welch PSD occupied bandwidth (~8-11 MHz, relaxed 7.0-12.5 MHz for noise/rolloff). */
	if (measured_bw < 7.0e6 || measured_bw > 12.5e6) {
		atomic_fetch_add(&p->bw_rejected, 1);
		return;
	}

	struct did_packet pkt;
	struct did_rx_meta meta;

	memset(&meta, 0, sizeof(meta));
	meta.center_hz = j->b.center_hz + coarse_cfo;
	meta.cfo_hz = coarse_cfo;
	meta.rssi_dbfs = (float)pwr_to_dbfs((double)j->b.power);
	meta.noise_dbfs = (float)pwr_to_dbfs((double)j->b.floor);

	did_ofdm_set_turbo_iters(w->ofdm, atomic_load(&p->turbo_iters));
	int dec_rc = did_ofdm_decode(w->ofdm, w->iq, nsamp, &pkt, &meta);

	if (dec_rc <= 0) {
		if (dec_rc < 0)
			atomic_fetch_add(&p->crc_failed, 1);
		else
			atomic_fetch_add(&p->zc_missed, 1);
		return;
	}

	int64_t pkt_sample = out_start + (int64_t)llround((double)meta.frame_offset * (p->cfg.fs / DID_BASEBAND_FS));

	if (pkt_sample < 0)
		pkt_sample = j->b.first;
	meta.t_ns = did_pipe_time_ns(p, pkt_sample);
	pthread_mutex_lock(&p->meta_lock);
	float less_db = gain_at_locked(p, pkt_sample);
	float bin_scale = j->b.n_bins > 0.5f ? j->b.n_bins : 1.0f;
	if (less_db == 0.0f && j->b.floor > 0.0f)
		p->top_floor = j->b.floor / bin_scale;
	float top_floor = p->top_floor;
	meta.has_fix = fix_at_locked(p, pkt_sample, &meta.fix);
	pthread_mutex_unlock(&p->meta_lock);

	if (less_db != DID_GAIN_UNKNOWN) {
		if (p->cfg.have_cal) {
			meta.have_dbm = 1;
			meta.rssi_dbm = meta.rssi_dbfs + p->cfg.cal_db + less_db;
			meta.noise_dbm = meta.noise_dbfs + p->cfg.cal_db + less_db;
		} else if (p->cfg.have_noise && j->b.floor > 0.0f) {
			float own = j->b.floor;

			if (less_db > 0.0f && top_floor > 0.0f)
				own = fminf(own, top_floor * bin_scale * powf(10.0f, -less_db / 10.0f));
			meta.have_dbm = 1;
			meta.rssi_dbm = p->cfg.noise_dbm + 10.0f * log10f(j->b.power / (own + 1e-20f) + 1e-20f);
			meta.noise_dbm = p->cfg.noise_dbm + 10.0f * log10f(j->b.floor / (own + 1e-20f) + 1e-20f);
		}
	}

	if (is_duplicate(p, &pkt, meta.t_ns)) {
		atomic_fetch_add(&p->duplicates, 1);
		return;
	}

	atomic_fetch_add(&p->packets, 1);
	if (meta.used_turbo)
		atomic_fetch_add(&p->turbo_decodes, 1);
	else
		atomic_fetch_add(&p->fast_decodes, 1);
	if (meta.has_fix)
		atomic_fetch_add(&p->located, 1);
	{
		int64_t prev = atomic_load_explicit(&p->last_pkt_sample, memory_order_relaxed);

		while (j->b.last > prev &&
		       !atomic_compare_exchange_weak_explicit(&p->last_pkt_sample, &prev, j->b.last,
							      memory_order_relaxed, memory_order_relaxed))
			;
	}

	did_track_add(p->trk, &pkt, &meta);

	if (p->on_event) {
		char json[2048];
		int jlen = did_packet_json(&pkt, &meta, json, sizeof(json));

		if (jlen > 0)
			p->on_event(p->cb_ctx, json, (size_t)jlen);
	}
}

static void *worker_main(void *arg)
{
	struct worker *w = arg;
	struct did_pipe *p = w->p;

	for (;;) {
		struct job j;

		pthread_mutex_lock(&p->q_lock);
		while (p->q_count == 0 && !atomic_load(&p->quit) && !p->draining)
			pthread_cond_wait(&p->q_cv, &p->q_lock);
		if (atomic_load(&p->quit) || p->q_count == 0) {
			pthread_mutex_unlock(&p->q_lock);
			break;
		}
		j = p->queue[p->q_head];
		p->q_head = (p->q_head + 1) % BURST_QUEUE;
		p->q_count--;
		pthread_mutex_unlock(&p->q_lock);

		if (p->cfg.drop_s < 1e8) {
			int64_t newest = p->view.final
						 ? (int64_t)(did_ring_completed(&p->view) * DID_SLICE_SAMPLES)
						 : atomic_load(&p->newest_sample);
			double age_s = (double)(newest - j.b.last) / p->cfg.fs;

			if (age_s > p->cfg.drop_s) {
				atomic_fetch_add(&p->bursts_dropped, 1);
				continue;
			}
		}
		process_job(w, &j);
	}
	return NULL;
}

static void on_burst(void *ctx, const struct did_burst *b)
{
	struct did_pipe *p = ctx;
	float dc_i = 0.0f, dc_q = 0.0f;

	did_detect_dc(p->det, &dc_i, &dc_q);
	atomic_fetch_add(&p->bursts, 1);

	pthread_mutex_lock(&p->q_lock);
	if (p->q_count >= BURST_QUEUE) {
		p->q_head = (p->q_head + 1) % BURST_QUEUE;
		p->q_count--;
		atomic_fetch_add(&p->bursts_dropped, 1);
	}
	p->queue[p->q_tail] = (struct job){ .b = *b, .dc_i = dc_i, .dc_q = dc_q };
	p->q_tail = (p->q_tail + 1) % BURST_QUEUE;
	p->q_count++;
	pthread_cond_signal(&p->q_cv);
	pthread_mutex_unlock(&p->q_lock);
}

static void *detector_main(void *arg)
{
	struct did_pipe *p = arg;
	const uint64_t stride = (uint64_t)did_detect_stride(p->det);
	const uint64_t keep = p->view.n_slices > p->view.slots + 64
				  ? (uint64_t)(p->view.n_slices - p->view.slots - 64)
				  : 0;
	uint64_t seq = p->start_seq;
	uint64_t last_expire = 0;
	uint64_t steps = 0;

	if (stride > 1 && (seq % stride))
		seq += stride - (seq % stride);

	setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10);

	while (!atomic_load_explicit(&p->quit, memory_order_relaxed)) {
		uint64_t upto = atomic_load_explicit(&p->drain_upto, memory_order_relaxed);
		uint64_t done = did_ring_completed(&p->view);
		uint64_t limit = (upto && upto < done) ? upto : done;

		if (seq >= limit) {
			if (p->view.final || (upto && seq >= upto))
				break;
			const struct timespec nap = { 0, 200000L };

			nanosleep(&nap, NULL);
			continue;
		}
		while (seq < limit && !atomic_load_explicit(&p->quit, memory_order_relaxed)) {
			if (keep && done - seq > keep) {
				uint64_t jump = done > 8 ? done - 8 : done;

				if (stride > 1)
					jump -= jump % stride;
				if (jump <= seq)
					jump = seq + stride;
				atomic_fetch_add(&p->slices_lost, jump - seq);
				seq = jump;
				did_detect_reset(p->det);
				if (seq >= limit)
					break;
			}
			if (seq + stride < limit) {
				const uint8_t *nxt = p->view.slices +
						     ((seq + stride) % p->view.n_slices) * (uint64_t)DID_SLICE_BYTES;

				__builtin_prefetch(nxt, 0, 1);
				__builtin_prefetch(nxt + 64, 0, 1);
			}
			const uint32_t *words = did_ring_slice(&p->view, seq);

			if (!words) {
				uint64_t done_now = did_ring_completed(&p->view);
				uint64_t jump = (done_now > seq && keep && done_now - seq > keep)
							? (done_now > 8 ? done_now - 8 : done_now)
							: seq + stride;

				if (stride > 1)
					jump -= jump % stride;
				if (jump <= seq)
					jump = seq + stride;
				atomic_fetch_add(&p->slices_lost, jump - seq);
				seq = jump;
				did_detect_reset(p->det);
				continue;
			}
			did_detect_slice(p->det, seq, words);
			uint64_t next = seq + stride;
			uint64_t adv = next <= limit ? stride : (limit - seq);

			atomic_fetch_add_explicit(&p->slices, adv, memory_order_relaxed);
			int64_t newest = (int64_t)((seq + adv) * DID_SLICE_SAMPLES);

			atomic_store_explicit(&p->newest_sample, newest, memory_order_relaxed);
			steps++;
			if ((steps & 31u) == 0) {
				float fl = did_detect_floor(p->det);

				if (fl > 0.0f) {
					pthread_mutex_lock(&p->meta_lock);
					if (gain_at_locked(p, newest) == 0.0f)
						p->top_floor = fl;
					pthread_mutex_unlock(&p->meta_lock);
				}
			}
			seq = next;

			if (!p->view.final && (steps & 0x1fffu) == 0) {
				uint64_t t_ns = did_pipe_time_ns(p, newest);

				if (t_ns < last_expire || t_ns > last_expire + 1000000000ull) {
					did_track_expire(p->trk, t_ns);
					last_expire = t_ns;
				}
			}
		}
	}
	did_detect_reset(p->det);
	return NULL;
}

static void halt_workers(struct did_pipe *p)
{
	pthread_mutex_lock(&p->q_lock);
	atomic_store(&p->quit, 1);
	pthread_cond_broadcast(&p->q_cv);
	pthread_mutex_unlock(&p->q_lock);

	if (p->det_created) {
		pthread_join(p->det_thread, NULL);
		p->det_created = 0;
	}
	for (int i = 0; i < p->cfg.workers; i++) {
		if (p->workers[i].created) {
			pthread_join(p->workers[i].thread, NULL);
			p->workers[i].created = 0;
		}
	}
	p->running = 0;
}

struct did_pipe *did_pipe_new(const struct did_pipe_cfg *cfg, const struct did_ring_view *view,
			      did_event_fn on_event, void *ctx)
{
	struct did_pipe *p = calloc(1, sizeof(*p));

	if (!p || !cfg || !view) {
		free(p);
		return NULL;
	}
	p->cfg = *cfg;
	if (p->cfg.workers < 1)
		p->cfg.workers = 1;
	if (p->cfg.workers > WORKER_MAX)
		p->cfg.workers = WORKER_MAX;
	if (p->cfg.max_icfo_bins < 0)
		p->cfg.max_icfo_bins = 10;
	if (p->cfg.turbo_iters < 0)
		p->cfg.turbo_iters = 8;
	p->view = *view;
	p->on_event = on_event;
	p->cb_ctx = ctx;
	atomic_store(&p->turbo_iters, p->cfg.turbo_iters);
	atomic_store(&p->last_pkt_sample, -1);

	struct did_detect_cfg dcfg = {
		.fs = cfg->fs,
		.lo_hz = cfg->lo_hz,
		.open_db = cfg->open_db > 0.0f ? cfg->open_db : 6.0f,
		.min_us = 420.0,
		.max_us = 880.0,
	};

	pthread_mutex_init(&p->q_lock, NULL);
	pthread_cond_init(&p->q_cv, NULL);
	pthread_mutex_init(&p->dedup_lock, NULL);
	pthread_mutex_init(&p->meta_lock, NULL);

	p->det = did_detect_new(&dcfg, on_burst, p);
	p->trk = did_track_new(cfg->expire_ms > 0.0 ? cfg->expire_ms : 60000.0);
	if (!p->det || !p->trk)
		goto fail;

	for (int i = 0; i < p->cfg.workers; i++) {
		struct worker *w = &p->workers[i];

		w->p = p;
		w->ddc = did_ddc_new(&p->view, p->cfg.fs, p->cfg.lo_hz);
		w->ofdm = did_ofdm_new(p->cfg.max_icfo_bins, p->cfg.turbo_iters);
		w->iq = malloc(WORKER_MAX_OUT * sizeof(cf));
		if (!w->ddc || !w->ofdm || !w->iq)
			goto fail;
	}
	return p;

fail:
	did_pipe_free(p);
	return NULL;
}

void did_pipe_free(struct did_pipe *p)
{
	if (!p)
		return;
	if (p->running)
		did_pipe_stop(p);
	for (int i = 0; i < WORKER_MAX; i++) {
		did_ddc_free(p->workers[i].ddc);
		did_ofdm_free(p->workers[i].ofdm);
		free(p->workers[i].iq);
	}
	did_detect_free(p->det);
	did_track_free(p->trk);
	pthread_mutex_destroy(&p->q_lock);
	pthread_cond_destroy(&p->q_cv);
	pthread_mutex_destroy(&p->dedup_lock);
	pthread_mutex_destroy(&p->meta_lock);
	free(p);
}

int did_pipe_start(struct did_pipe *p, uint64_t from_seq, uint64_t epoch_ns)
{
	if (!p || p->running)
		return -1;

	pthread_mutex_lock(&p->q_lock);
	p->q_head = p->q_tail = p->q_count = 0;
	atomic_store(&p->quit, 0);
	p->draining = 0;
	p->start_seq = from_seq;
	atomic_store(&p->drain_upto, 0);
	pthread_mutex_unlock(&p->q_lock);

	pthread_mutex_lock(&p->meta_lock);
	p->clock_set = 0;
	memset(&p->clock, 0, sizeof(p->clock));
	if (p->ever_started) {
		p->n_gains = 0;
		p->top_floor = 0.0f;
	}
	p->ever_started = 1;
	p->epoch_ns = epoch_ns;
	p->epoch_sample = (int64_t)(from_seq * DID_SLICE_SAMPLES);
	pthread_mutex_unlock(&p->meta_lock);

	did_detect_reset(p->det);
	pthread_attr_t attr;

	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, THREAD_STACK_BYTES);
	for (int i = 0; i < p->cfg.workers; i++) {
		if (pthread_create(&p->workers[i].thread, &attr, worker_main, &p->workers[i])) {
			pthread_attr_destroy(&attr);
			halt_workers(p);
			return -1;
		}
		p->workers[i].created = 1;
	}
	if (pthread_create(&p->det_thread, &attr, detector_main, p)) {
		pthread_attr_destroy(&attr);
		halt_workers(p);
		return -1;
	}
	pthread_attr_destroy(&attr);
	p->det_created = 1;
	p->running = 1;
	return 0;
}

void did_pipe_stop(struct did_pipe *p)
{
	if (!p || !p->running)
		return;
	halt_workers(p);
}

void did_pipe_set_lo(struct did_pipe *p, double lo_hz)
{
	if (!p || p->running)
		return;
	p->cfg.lo_hz = lo_hz;
	did_detect_set_lo(p->det, lo_hz);
	for (int i = 0; i < p->cfg.workers; i++)
		did_ddc_set_lo(p->workers[i].ddc, lo_hz);
	pthread_mutex_lock(&p->meta_lock);
	p->top_floor = 0.0f;
	pthread_mutex_unlock(&p->meta_lock);
}

void did_pipe_drain(struct did_pipe *p, uint64_t upto_seq)
{
	if (!p || !p->running)
		return;
	atomic_store(&p->drain_upto, upto_seq);

	if (p->det_created) {
		pthread_join(p->det_thread, NULL);
		p->det_created = 0;
	}
	pthread_mutex_lock(&p->q_lock);
	p->draining = 1;
	pthread_cond_broadcast(&p->q_cv);
	pthread_mutex_unlock(&p->q_lock);

	for (int i = 0; i < p->cfg.workers; i++) {
		if (p->workers[i].created) {
			pthread_join(p->workers[i].thread, NULL);
			p->workers[i].created = 0;
		}
	}
	p->running = 0;
}

void did_pipe_stats(struct did_pipe *p, struct did_pipe_stats *out)
{
	memset(out, 0, sizeof(*out));
	if (!p)
		return;
	out->slices = atomic_load(&p->slices);
	out->slices_lost = atomic_load(&p->slices_lost);
	out->bursts = atomic_load(&p->bursts);
	out->bursts_dropped = atomic_load(&p->bursts_dropped);
	out->bursts_lapped = atomic_load(&p->bursts_lapped);
	out->images = did_detect_images(p->det);
	out->bw_rejected = atomic_load(&p->bw_rejected);
	out->zc_missed = atomic_load(&p->zc_missed);
	out->crc_failed = atomic_load(&p->crc_failed);
	out->packets = atomic_load(&p->packets);
	out->fast_decodes = atomic_load(&p->fast_decodes);
	out->turbo_decodes = atomic_load(&p->turbo_decodes);
	out->duplicates = atomic_load(&p->duplicates);
	out->located = atomic_load(&p->located);
	out->clock_sets = atomic_load(&p->clock_sets);

	int64_t last_nb = -1, last_wb = -1;

	did_detect_rf_activity(p->det, &out->nb_c2_bursts, &out->wb_ofdm_bursts, &last_nb, &last_wb);

	/* 3-state passive RF link classification: ambient / controller_only / linked. */
	int64_t newest = atomic_load(&p->newest_sample);
	int64_t last_pkt = atomic_load(&p->last_pkt_sample);
	int64_t hold = p->view.final ? (int64_t)1e15 : (int64_t)llround(5.0 * p->cfg.fs);
	int has_pkt = (last_pkt >= 0 && newest - last_pkt <= hold);
	int has_wb = (last_wb >= 0 && newest - last_wb <= hold);
	int has_nb = (last_nb >= 0 && newest - last_nb <= hold);

	if (has_pkt || has_wb)
		out->rf_state = DID_RF_LINKED;
	else if (has_nb)
		out->rf_state = DID_RF_CONTROLLER_ONLY;
	else
		out->rf_state = DID_RF_AMBIENT;

	uint64_t conv = 0;

	for (int i = 0; i < p->cfg.workers; i++)
		if (p->workers[i].ddc)
			conv += (uint64_t)did_ddc_converted(p->workers[i].ddc);
	out->converted = conv;

	pthread_mutex_lock(&p->q_lock);
	out->queued = p->q_count;
	pthread_mutex_unlock(&p->q_lock);

	out->drones_active = did_track_count(p->trk);
}

int did_pipe_take_peak(struct did_pipe *p)
{
	return p && p->det ? did_detect_take_peak(p->det) : 0;
}

int did_pipe_take_clips(struct did_pipe *p)
{
	return p && p->det ? did_detect_take_clips(p->det) : 0;
}

int did_pipe_fix(struct did_pipe *p, int64_t at, const struct gps_fix *fix)
{
	int did_set = 0;

	if (!p || !fix)
		return 0;
	pthread_mutex_lock(&p->meta_lock);
	if (p->n_fixes < FIX_LOG) {
		p->fixes[p->n_fixes++] = (struct fix_entry){ .at = at, .fix = *fix };
	} else {
		memmove(&p->fixes[0], &p->fixes[1], (FIX_LOG - 1) * sizeof(p->fixes[0]));
		p->fixes[FIX_LOG - 1] = (struct fix_entry){ .at = at, .fix = *fix };
	}
	if (fix->utc_ns) {
		if (!p->clock_set) {
			p->epoch_ns = fix->utc_ns;
			p->epoch_sample = at;
			p->clock_set = 1;
			did_set = 1;
			atomic_fetch_add(&p->clock_sets, 1);
		} else {
			double dt_s = (double)(at - p->epoch_sample) / p->cfg.fs;
			int64_t delta_ns = (int64_t)llround(dt_s * 1e9);
			uint64_t cur = (delta_ns < 0 && (uint64_t)(-delta_ns) > p->epoch_ns)
					       ? 0ull
					       : (p->epoch_ns + (uint64_t)delta_ns);
			int64_t off = (int64_t)(fix->utc_ns - cur);

			if (gps_clock_off(&p->clock, off)) {
				p->epoch_ns = fix->utc_ns;
				p->epoch_sample = at;
				did_set = 1;
				atomic_fetch_add(&p->clock_sets, 1);
			}
		}
	}
	pthread_mutex_unlock(&p->meta_lock);
	return did_set;
}

int64_t did_pipe_newest(struct did_pipe *p)
{
	return p ? atomic_load(&p->newest_sample) : 0;
}

void did_pipe_gain(struct did_pipe *p, int64_t at, float less_db)
{
	if (!p)
		return;
	pthread_mutex_lock(&p->meta_lock);
	float prev = p->n_gains > 0 ? p->gains[p->n_gains - 1].less_db : 0.0f;

	if (prev == 0.0f && less_db > 0.0f && p->top_floor <= 0.0f && p->det) {
		float f = did_detect_floor(p->det);

		if (f > 0.0f)
			p->top_floor = f;
	}
	if (p->n_gains < DID_GAINS) {
		p->gains[p->n_gains++] = (struct gain_entry){ .at = at, .less_db = less_db };
	} else {
		memmove(&p->gains[0], &p->gains[1], (DID_GAINS - 1) * sizeof(p->gains[0]));
		p->gains[DID_GAINS - 1] = (struct gain_entry){ .at = at, .less_db = less_db };
	}
	pthread_mutex_unlock(&p->meta_lock);
}

int did_pipe_drones_json(struct did_pipe *p, char *dst, size_t cap)
{
	if (!p || !p->trk) {
		struct did_sb sb;

		did_sb_init(&sb, dst, cap);
		did_sb_puts(&sb, "[]");
		return (int)sb.len;
	}
	uint64_t now_ns = p->view.final ? 0 : did_pipe_time_ns(p, did_pipe_newest(p));

	return did_track_json(p->trk, dst, cap, now_ns);
}

void did_pipe_clear_drones(struct did_pipe *p)
{
	if (p && p->trk)
		did_track_clear(p->trk);
}

void did_pipe_set_turbo_iters(struct did_pipe *p, int iters)
{
	if (!p || iters < 0 || iters > 20)
		return;
	atomic_store(&p->turbo_iters, iters);
}
