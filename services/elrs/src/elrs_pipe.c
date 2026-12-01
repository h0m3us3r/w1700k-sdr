// SPDX-License-Identifier: MIT
/* ExpressLRS wideband receiver pipeline (elrs.h):
 *   - Detector thread follows the capture ring slice-by-slice and queues bursts.
 *   - Worker pool runs on-demand DDC + LoRa / FLRC demodulation + protocol state machine.
 *   - Decodes all bursts by default, automatically shedding to telemetry-only (+ sync + ~3 RC/s)
 *     when queue lag exceeds `shed_s`, and dropping bursts beyond `drop_s`.
 *   - Schedules targeted follow-up telemetry windows immediately after TX packets at TLM slots.
 *   - Tracks gain steps and computes dBm levels from either --cal or -95 dBm noise-floor ratio.
 *   - Tracks GPS fixes and receiver clock drift via sniffer/src/gps.c.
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

#include "elrs.h"

#define QUEUE_CAP 4096
#define FIXES_CAP 64
#define THREAD_STACK_BYTES (1u << 20)
#define WORK_BUF_SAMPLES 65536		/* ~40 ms at 1.625 Msps, ~25 ms at 2.6 Msps */
#define MAX_PKTS_PER_BURST 8
#define SYNC_SCAN_WIN_S 0.032		/* 32 ms coherent LoRa scan window (~52k samples @ 1.625 Msps) */
#define SYNC_SCAN_PERIOD_S 0.320	/* 10% duty cycle alternating sync ch 40 (v4) and ch 41 (v3) */
#define SYNC_SCAN_MAX_QUEUE 8		/* skip blind scan if worker queue is busy */
#define WEAK_HOP_CHECK_S 0.002		/* check weak locked links' due hop windows every ~2 ms */

struct elrs_job {
	struct elrs_burst b;
	float dc_i, dc_q;
	int is_tlm_win;			/* 1: targeted follow-up telemetry or weak-hop window */
	int is_sync_scan;		/* 1: duty-cycled coherent below-noise-floor sync channel scan */
	int is_gemini_pair;		/* 1: had simultaneous partner on (ch+40)%80 (uplink Gemini TX) */
	int tlm_rate_id;
};

#define RECENT_CAP 16

struct elrs_recent_burst {
	int used;
	int channel;
	int64_t first, last;
	unsigned int q_slot;
};

struct elrs_worker {
	struct elrs_pipe *p;
	pthread_t thread;
	struct elrs_ddc *ddc;
	struct elrs_lora_rx *lora;
	struct elrs_flrc_rx *flrc;
	cf *buf;
	int id;
};

struct elrs_located {
	int64_t at;
	struct gps_fix fix;
};

struct elrs_gain_step {
	int64_t at;
	float less_db;
};

struct elrs_pipe {
	struct elrs_pipe_cfg cfg;
	struct elrs_ring_view view;
	struct elrs_detect *det;
	struct elrs_proto *proto;
	pthread_t detector;
	struct elrs_worker *workers;
	struct elrs_job queue[QUEUE_CAP];
	unsigned int head, tail;
	pthread_mutex_t lock;
	pthread_cond_t ready, idle;
	int busy;
	int running;
	int ever_started;
	int have_utc;
	atomic_int stopping, detecting, mode;
	_Atomic uint64_t from_seq, drain_upto;
	_Atomic uint64_t epoch_ns, next_seq;
	_Atomic uint64_t n_slices_gap, n_bursts, n_bursts_shed, n_bursts_dropped, n_bursts_lapped;
	_Atomic uint64_t n_lora_pkts, n_flrc_pkts, n_tlm_windows, n_sync_scans, n_converted, n_located, n_clock_sets;
	pthread_mutex_t fix_lock;
	struct elrs_located fixes[FIXES_CAP];
	unsigned int n_fixes;
	struct gps_clock clock;
	pthread_mutex_t gain_lock;
	struct elrs_gain_step gains[ELRS_GAINS];
	unsigned int n_gains, n_gains_met;
	float less_db;
	float top[ELRS_CHANNELS];
	atomic_int gains_ahead;
	/* Detector-thread-only ring of recent bursts for simultaneous Gemini pair deduplication. */
	struct elrs_recent_burst recent[RECENT_CAP];
	unsigned int recent_idx;
};

static void gains_met(struct elrs_pipe *p, uint64_t seq)
{
	pthread_mutex_lock(&p->gain_lock);
	while (p->n_gains_met < p->n_gains) {
		const struct elrs_gain_step *g = &p->gains[p->n_gains_met % ELRS_GAINS];

		if (g->at > (int64_t)seq * ELRS_SLICE_SAMPLES)
			break;
		if (p->less_db == 0.0f && g->less_db != 0.0f) {
			for (int ch = 0; ch < ELRS_CHANNELS; ch++)
				p->top[ch] = elrs_detect_floor(p->det, ch);
		}
		p->less_db = g->less_db;
		p->n_gains_met++;
		atomic_fetch_sub(&p->gains_ahead, 1);
	}
	pthread_mutex_unlock(&p->gain_lock);
}

static float gain_at(struct elrs_pipe *p, int64_t sample, int channel, float *top)
{
	float less_db;

	pthread_mutex_lock(&p->gain_lock);
	less_db = p->n_gains > ELRS_GAINS ? ELRS_GAIN_UNKNOWN : 0.0f;
	for (unsigned int back = 1; back <= ELRS_GAINS && back <= p->n_gains; back++) {
		const struct elrs_gain_step *g = &p->gains[(p->n_gains - back) % ELRS_GAINS];

		if (g->at <= sample) {
			less_db = g->less_db;
			break;
		}
	}
	*top = (channel >= 0 && channel < ELRS_CHANNELS) ? p->top[channel] : 0.0f;
	pthread_mutex_unlock(&p->gain_lock);
	return less_db;
}

static uint64_t stream_ns(const struct elrs_pipe *p, int64_t sample)
{
	double since = (double)(sample - (int64_t)p->from_seq * ELRS_SLICE_SAMPLES) / p->cfg.fs;

	return since > 0.0 ? (uint64_t)llround(since * 1e9) : 0;
}

static int located(struct elrs_pipe *p, int64_t sample, struct gps_fix *out)
{
	const int64_t keeps = (int64_t)(ELRS_FIX_KEEPS_S * p->cfg.fs);
	int found = 0;

	pthread_mutex_lock(&p->fix_lock);
	for (unsigned int back = 1; back <= FIXES_CAP && back <= p->n_fixes; back++) {
		const struct elrs_located *l = &p->fixes[(p->n_fixes - back) % FIXES_CAP];

		if (l->at > sample)
			continue;
		if (sample - l->at <= keeps) {
			*out = l->fix;
			found = 1;
		}
		break;
	}
	pthread_mutex_unlock(&p->fix_lock);
	return found;
}

static void enqueue_job(struct elrs_pipe *p, const struct elrs_job *job)
{
	pthread_mutex_lock(&p->lock);
	if (p->tail - p->head >= QUEUE_CAP) {
		p->head++;
		atomic_fetch_add(&p->n_bursts_dropped, 1);
	}
	p->queue[p->tail++ % QUEUE_CAP] = *job;
	pthread_cond_signal(&p->ready);
	pthread_mutex_unlock(&p->lock);
}

static void fill_meta(struct elrs_pipe *p, const struct elrs_burst *b, int64_t pkt_sample, int64_t end_sample,
		      int rate_id, float power, float snr_db, float cfo_hz, struct elrs_rx_meta *m)
{
	const float full = 8192.0f * 8192.0f;
	float top = 0.0f;
	float less_db = gain_at(p, pkt_sample, b->channel, &top);
	float sig_pwr = power > 0.0f ? power : b->power;

	memset(m, 0, sizeof(*m));
	m->sample = pkt_sample;
	m->end_sample = end_sample;
	m->t_ns = atomic_load(&p->epoch_ns) + stream_ns(p, pkt_sample);
	m->channel = b->channel;
	m->rate_id = rate_id;
	m->rssi_dbfs = 10.0f * log10f(sig_pwr / full + 1e-20f);
	m->snr_db = snr_db;
	m->cfo_hz = cfo_hz;

	/* dBm level from calibration or -95 dBm receiver noise floor (same formula as sniffer/src/sniff.c). */
	if (p->cfg.have_cal && less_db >= 0.0f) {
		m->have_dbm = 1;
		m->rssi_dbm = m->rssi_dbfs + p->cfg.cal_db + less_db;
	} else if (p->cfg.have_noise && b->floor > 0.0f) {
		float own = b->floor;

		if (less_db > 0.0f && top > 0.0f)
			own = fminf(own, top * powf(10.0f, -less_db / 10.0f));
		m->have_dbm = 1;
		m->rssi_dbm = p->cfg.noise_dbm + 10.0f * log10f(sig_pwr / (own + 1e-20f) + 1e-20f);
	}
	m->has_fix = located(p, pkt_sample, &m->fix);
	if (m->has_fix)
		atomic_fetch_add(&p->n_located, 1);
}

static void maybe_schedule_tlm(struct elrs_pipe *p, const struct elrs_job *orig, const struct elrs_tlm_req *req)
{
	if (!req->valid || orig->is_tlm_win)
		return;
	struct elrs_job follow = {
		.b = {
			.channel = req->channel,
			.alt = -1,
			.hint = elrs_rates[req->rate_id].modem == ELRS_MODEM_FLRC ? ELRS_HINT_FLRC : ELRS_HINT_LORA,
			.first = req->first_sample,
			.last = req->last_sample,
			.power = orig->b.power,
			.floor = orig->b.floor,
		},
		.dc_i = orig->dc_i,
		.dc_q = orig->dc_q,
		.is_tlm_win = 1,
		.tlm_rate_id = req->rate_id,
	};

	atomic_fetch_add(&p->n_tlm_windows, 1);
	enqueue_job(p, &follow);
}

static void work(struct elrs_worker *w, const struct elrs_job *job)
{
	struct elrs_pipe *p = w->p;
	double behind = (double)((int64_t)elrs_ring_completed(&p->view) * ELRS_SLICE_SAMPLES - job->b.first) /
			p->cfg.fs;

	if (behind > p->cfg.drop_s) {
		atomic_fetch_add(&p->n_bursts_dropped, 1);
		return;
	}
	if (job->is_sync_scan) {
		if (!p->view.final && behind > 0.05)
			return;
		atomic_fetch_add(&p->n_sync_scans, 1);
	}
	int user_tlm = (atomic_load(&p->mode) == ELRS_MODE_TLM);
	int auto_shed = (behind > p->cfg.shed_s);
	int locked_has_lora = 0, locked_has_flrc = 0, any_locked = 0;
	unsigned int locked_lora_mask = 0;
	int on_locked = (!job->is_tlm_win && !job->is_sync_scan) &&
			elrs_proto_match_locked(p->proto, job->b.channel, job->b.first,
						&locked_has_lora, &locked_has_flrc,
						&locked_lora_mask, &any_locked);

	/* Under auto-shedding (workers behind due to 2.4 GHz clutter), shed non-locked clutter bursts
	 * FIRST (in both all and tlm modes) so locked links' telemetry/MAVLink streams never lose
	 * chunks to Wi-Fi/BLE noise!
	 * In live tlm mode with a locked link, shed non-locked clutter proactively:
	 *   - always keep sync channels 40/41 (instant discovery of any new ELRS link)
	 *   - shed 100% of non-locked non-sync clutter when lag > 50 ms
	 *   - shed 75% (keep 1-in-4 for blind RC-only discovery) when lag > 15 ms, freeing 1+ core. */
	if (!job->is_tlm_win && !job->is_sync_scan && any_locked && !on_locked &&
	    job->b.channel != ELRS_SYNC_CH && job->b.channel != ELRS_SYNC_CH_V3) {
		int shed_clutter = 0;

		if (auto_shed)
			shed_clutter = 1;
		else if (user_tlm && !p->view.final && p->cfg.shed_s > 0.0) {
			if (behind > 0.05)
				shed_clutter = 1;
			else if (behind > 0.015 && ((atomic_fetch_add_explicit(&p->n_bursts_shed, 0,
									       memory_order_relaxed) +
						     (uint64_t)job->b.channel + (uint64_t)(job->b.first >> 11)) & 3u) != 0u)
				shed_clutter = 1;
		}
		if (shed_clutter) {
			atomic_fetch_add(&p->n_bursts_shed, 1);
			return;
		}
	}
	if (!job->is_tlm_win && !job->is_sync_scan && job->is_gemini_pair && p->cfg.shed_s > 0.0 &&
	    behind > 1.5 * p->cfg.shed_s && !user_tlm) {
		atomic_fetch_add(&p->n_bursts_shed, 1);
		return;
	}
	if (!job->is_tlm_win && !job->is_sync_scan && user_tlm &&
	    !elrs_proto_should_decode_ex(p->proto, job->b.channel, job->b.first, 1, job->is_gemini_pair)) {
		atomic_fetch_add(&p->n_bursts_shed, 1);
		return;
	}

	int try_flrc = (job->b.hint == ELRS_HINT_FLRC || job->b.hint == ELRS_HINT_BOTH);
	int try_lora = (job->b.hint == ELRS_HINT_LORA || job->b.hint == ELRS_HINT_BOTH);
	unsigned int lora_mask = 0;

	if (job->is_sync_scan) {
		try_lora = 1;
		try_flrc = 0;
		lora_mask = 0;
	} else if (job->is_tlm_win) {
		if (elrs_rates[job->tlm_rate_id].modem == ELRS_MODEM_FLRC) {
			try_flrc = 1;
			try_lora = 0;
		} else {
			try_flrc = 0;
			try_lora = 1;
			lora_mask = 1u << job->tlm_rate_id;
		}
	} else if (on_locked) {
		/* Fast-path for locked links: use the exact known modem & LoRa rate(s) first, skipping
		 * redundant SF scans and FLRC extraction on known LoRa hops (and vice versa). */
		try_lora = locked_has_lora;
		try_flrc = locked_has_flrc;
		lora_mask = locked_lora_mask;
	}

	int got_any = 0;

	if (try_lora) {
		int64_t out_start = 0;
		int n = elrs_ddc_extract(w->ddc, job->b.channel, job->b.first, job->b.last,
					 job->dc_i, job->dc_q, ELRS_LORA_FS_HZ, w->buf, WORK_BUF_SAMPLES, &out_start);

		atomic_fetch_add(&p->n_converted, (uint64_t)elrs_ddc_converted(w->ddc));
		if (elrs_ddc_lapped(w->ddc)) {
			atomic_fetch_add(&p->n_bursts_lapped, 1);
			return;
		}
		if (n > 0) {
			struct elrs_lora_pkt pkts[MAX_PKTS_PER_BURST];
			int np = elrs_lora_demod(w->lora, w->buf, n, lora_mask, pkts, MAX_PKTS_PER_BURST);

			for (int i = 0; i < np; i++) {
				struct elrs_rx_meta m;
				struct elrs_tlm_req treq = { 0 };
				int64_t s0 = out_start + (int64_t)llround((double)pkts[i].sample_offset *
									  (p->cfg.fs / ELRS_LORA_FS_HZ));
				int64_t s1 = out_start + (int64_t)llround((double)pkts[i].end_offset *
									  (p->cfg.fs / ELRS_LORA_FS_HZ));

				fill_meta(p, &job->b, s0, s1, pkts[i].rate_id, pkts[i].power,
					  pkts[i].snr_db, pkts[i].cfo_hz, &m);
				atomic_fetch_add(&p->n_lora_pkts, 1);
				elrs_proto_feed_lora(p->proto, &pkts[i], &m, &treq);
				/* Only schedule follow-up if the burst didn't already cover the downlink window. */
				if (treq.valid && i + 1 == np && treq.last_sample > job->b.last)
					maybe_schedule_tlm(p, job, &treq);
				got_any = 1;
			}
		}
	}

	if (try_flrc && !got_any) {
		int64_t out_start = 0;
		int n = elrs_ddc_extract(w->ddc, job->b.channel, job->b.first, job->b.last,
					 job->dc_i, job->dc_q, ELRS_FLRC_FS_HZ, w->buf, WORK_BUF_SAMPLES, &out_start);

		atomic_fetch_add(&p->n_converted, (uint64_t)elrs_ddc_converted(w->ddc));
		if (elrs_ddc_lapped(w->ddc)) {
			atomic_fetch_add(&p->n_bursts_lapped, 1);
			return;
		}
		if (n > 0) {
			uint32_t known[64];
			int n_known = elrs_proto_known_flrc_syncs(p->proto, known, 64);
			struct elrs_flrc_pkt pkts[MAX_PKTS_PER_BURST];
			int np = elrs_flrc_demod(w->flrc, w->buf, n, known, n_known, pkts, MAX_PKTS_PER_BURST);

			for (int i = 0; i < np; i++) {
				struct elrs_rx_meta m;
				struct elrs_tlm_req treq = { 0 };
				int64_t s0 = out_start + (int64_t)llround((double)pkts[i].sample_offset *
									  (p->cfg.fs / ELRS_FLRC_FS_HZ));
				int64_t s1 = out_start + (int64_t)llround((double)pkts[i].end_offset *
									  (p->cfg.fs / ELRS_FLRC_FS_HZ));

				fill_meta(p, &job->b, s0, s1,
					  pkts[i].is_gfsk ? ELRS_RATE_DK500 : ELRS_RATE_F1000,
					  pkts[i].power, pkts[i].snr_db, pkts[i].cfo_hz, &m);
				atomic_fetch_add(&p->n_flrc_pkts, 1);
				elrs_proto_feed_flrc(p->proto, &pkts[i], &m, &treq);
				if (treq.valid && i + 1 == np && treq.last_sample > job->b.last)
					maybe_schedule_tlm(p, job, &treq);
			}
		}
	}
}

static void *worker_main(void *arg)
{
	struct elrs_worker *w = arg;
	struct elrs_pipe *p = w->p;

	for (;;) {
		struct elrs_job job;

		pthread_mutex_lock(&p->lock);
		while (p->head == p->tail && !atomic_load(&p->stopping))
			pthread_cond_wait(&p->ready, &p->lock);
		if (p->head == p->tail) {
			pthread_mutex_unlock(&p->lock);
			return NULL;
		}
		job = p->queue[p->head++ % QUEUE_CAP];
		p->busy++;
		pthread_mutex_unlock(&p->lock);

		work(w, &job);

		pthread_mutex_lock(&p->lock);
		p->busy--;
		pthread_cond_broadcast(&p->idle);
		pthread_mutex_unlock(&p->lock);
	}
}

static void on_burst(void *ctx, const struct elrs_burst *b)
{
	struct elrs_pipe *p = ctx;
	struct elrs_job job = { .b = *b };
	const int64_t gem_tol = (int64_t)(0.0008 * p->cfg.fs);
	int partner_ch = elrs_gemini_ch(b->channel);

	elrs_detect_dc(p->det, &job.dc_i, &job.dc_q);
	atomic_fetch_add(&p->n_bursts, 1);

	/* Deduplicate simultaneous Gemini TX pairs (identical bursts on ch and (ch+40)%80) once
	 * the link is locked: keep the stronger copy and tag it as a Gemini uplink pair, cutting
	 * high-rate Gemini UL DDC+demod load in half with zero packet loss. */
	for (int i = 0; i < RECENT_CAP; i++) {
		struct elrs_recent_burst *r = &p->recent[i];

		if (!r->used || r->channel != partner_ch)
			continue;
		if (llabs(r->first - b->first) > gem_tol || llabs(r->last - b->last) > gem_tol)
			continue;
		if (!elrs_proto_match_locked(p->proto, b->channel, b->first, NULL, NULL, NULL, NULL))
			break;
		pthread_mutex_lock(&p->lock);
		if (r->q_slot >= p->head && r->q_slot < p->tail) {
			struct elrs_job *q = &p->queue[r->q_slot % QUEUE_CAP];

			q->is_gemini_pair = 1;
			if (b->power > q->b.power) {
				q->b = *b;
				q->dc_i = job.dc_i;
				q->dc_q = job.dc_q;
			}
		}
		pthread_mutex_unlock(&p->lock);
		r->used = 0;
		atomic_fetch_add(&p->n_bursts_shed, 1);
		return;
	}

	pthread_mutex_lock(&p->lock);
	if (p->tail - p->head >= QUEUE_CAP) {
		p->head++;
		atomic_fetch_add(&p->n_bursts_dropped, 1);
	}
	unsigned int slot = p->tail;

	p->queue[p->tail++ % QUEUE_CAP] = job;
	pthread_cond_signal(&p->ready);
	pthread_mutex_unlock(&p->lock);

	struct elrs_recent_burst *rec = &p->recent[p->recent_idx++ % RECENT_CAP];

	rec->used = 1;
	rec->channel = b->channel;
	rec->first = b->first;
	rec->last = b->last;
	rec->q_slot = slot;
}

static void *detector_main(void *arg)
{
	struct elrs_pipe *p = arg;
	const uint64_t stride = (uint64_t)elrs_detect_stride(p->det);
	const uint64_t safe_keep = p->view.n_slices > p->view.slots + 64
				       ? (uint64_t)(p->view.n_slices - p->view.slots - 64)
				       : 0;
	const uint64_t sync_win_slices = (uint64_t)llround(SYNC_SCAN_WIN_S * p->cfg.fs / (double)ELRS_SLICE_SAMPLES);
	const uint64_t sync_step_slices = (uint64_t)llround(SYNC_SCAN_PERIOD_S * p->cfg.fs / (double)ELRS_SLICE_SAMPLES);
	const uint64_t weak_step_slices = (uint64_t)llround(WEAK_HOP_CHECK_S * p->cfg.fs / (double)ELRS_SLICE_SAMPLES);
	uint64_t seq = atomic_load(&p->from_seq);
	uint64_t start_seq = seq;

	if (stride > 1 && (seq % stride))
		seq += stride - (seq % stride);

	uint64_t next_sync_seq = seq + sync_win_slices;
	uint64_t next_weak_seq = seq + (weak_step_slices > 0 ? weak_step_slices : 1);
	int sync_toggle = 0;

	setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10);
	while (!atomic_load_explicit(&p->stopping, memory_order_relaxed)) {
		uint64_t done = elrs_ring_completed(&p->view);
		uint64_t upto = atomic_load_explicit(&p->drain_upto, memory_order_relaxed);
		uint64_t limit = (upto && upto < done) ? upto : done;

		if (seq >= limit) {
			if (p->view.final || (upto && seq >= upto))
				break;
			const struct timespec nap = { 0, 200000L };

			nanosleep(&nap, NULL);
			continue;
		}
		while (seq < limit && !atomic_load_explicit(&p->stopping, memory_order_relaxed)) {
			if (safe_keep && done - seq > safe_keep) {
				/* Jump stride-aligned to the fresh head of the ring so workers keep headroom. */
				uint64_t jump = done > 8 ? done - 8 : done;

				if (stride > 1)
					jump -= jump % stride;
				if (jump <= seq)
					jump = seq + stride;
				atomic_fetch_add(&p->n_slices_gap, jump - seq);
				elrs_detect_slice(p->det, seq, NULL);
				seq = jump;
				next_sync_seq = seq + sync_win_slices;
				next_weak_seq = seq + (weak_step_slices > 0 ? weak_step_slices : 1);
				if (seq >= limit)
					break;
			}
			if (seq + stride < limit) {
				const uint8_t *nxt = p->view.slices +
						     ((seq + stride) % p->view.n_slices) * (uint64_t)ELRS_SLICE_BYTES;

				__builtin_prefetch(nxt, 0, 1);
				__builtin_prefetch(nxt + 64, 0, 1);
			}
			if (atomic_load_explicit(&p->gains_ahead, memory_order_relaxed) > 0)
				gains_met(p, seq);
			const uint32_t *w = elrs_ring_slice(&p->view, seq);

			elrs_detect_slice(p->det, seq, w);
			seq += stride;
			atomic_store_explicit(&p->next_seq, seq < limit ? seq : limit, memory_order_relaxed);

			/* Duty-cycled coherent LoRa scan on sync channels 40 (v4) & 41 (v3) to catch
			 * distant below-noise-floor (-5 to -10 dB SNR) transmitters invisible to FFT power. */
			if (sync_win_slices > 0 && seq >= next_sync_seq) {
				int ch = (sync_toggle++ & 1) ? ELRS_SYNC_CH_V3 : ELRS_SYNC_CH;

				next_sync_seq = seq + sync_step_slices;
				if (fabs(elrs_channel_hz(ch) - p->cfg.lo_hz) + 0.5e6 <= 0.45 * p->cfg.fs) {
					pthread_mutex_lock(&p->lock);
					unsigned int qlen = p->tail - p->head;
					pthread_mutex_unlock(&p->lock);
					if (qlen < SYNC_SCAN_MAX_QUEUE) {
						uint64_t s0 = seq > sync_win_slices ? seq - sync_win_slices : start_seq;

						if (s0 < start_seq)
							s0 = start_seq;
						struct elrs_job sjob = {
							.b = {
								.channel = ch,
								.alt = -1,
								.hint = ELRS_HINT_LORA,
								.first = (int64_t)s0 * ELRS_SLICE_SAMPLES,
								.last = (int64_t)seq * ELRS_SLICE_SAMPLES,
								.floor = elrs_detect_floor(p->det, ch),
							},
							.is_sync_scan = 1,
						};

						elrs_detect_dc(p->det, &sjob.dc_i, &sjob.dc_q);
						enqueue_job(p, &sjob);
					}
				}
			}

			/* Targeted hop-window tracking for weak locked LoRa links (SNR < 5 dB). */
			if (weak_step_slices > 0 && seq >= next_weak_seq) {
				next_weak_seq = seq + weak_step_slices;
				pthread_mutex_lock(&p->lock);
				unsigned int qlen = p->tail - p->head;
				pthread_mutex_unlock(&p->lock);
				if (qlen < 16) {
					struct elrs_tlm_req wreqs[4];
					int nw = elrs_proto_due_weak_hops(p->proto, (int64_t)seq * ELRS_SLICE_SAMPLES,
									  atomic_load(&p->mode) == ELRS_MODE_TLM,
									  wreqs, 4);

					for (int wi = 0; wi < nw; wi++) {
						int ch = wreqs[wi].channel;

						if (fabs(elrs_channel_hz(ch) - p->cfg.lo_hz) + 0.5e6 > 0.45 * p->cfg.fs)
							continue;
						int64_t min_s = (int64_t)start_seq * ELRS_SLICE_SAMPLES;
						int64_t f_s = wreqs[wi].first_sample > min_s ? wreqs[wi].first_sample
											     : min_s;
						struct elrs_job wjob = {
							.b = {
								.channel = ch,
								.alt = -1,
								.hint = ELRS_HINT_LORA,
								.first = f_s,
								.last = wreqs[wi].last_sample,
								.floor = elrs_detect_floor(p->det, ch),
							},
							.is_tlm_win = 1,
							.tlm_rate_id = wreqs[wi].rate_id,
						};

						elrs_detect_dc(p->det, &wjob.dc_i, &wjob.dc_q);
						enqueue_job(p, &wjob);
					}
				}
			}
		}
	}
	/* Flush any open bursts at end of recording/stream (unless aborting immediately). */
	if (!atomic_load(&p->stopping))
		elrs_detect_slice(p->det, seq, NULL);
	/* In offline replay (view.final), detector_main scans faster than worker lock completion:
	 * drain queued bursts once so any newly-locked weak/fading LoRa link gets its scheduled hops. */
	if (p->view.final && !atomic_load(&p->stopping) && weak_step_slices > 0) {
		pthread_mutex_lock(&p->lock);
		while ((p->head != p->tail || p->busy > 0) && !atomic_load(&p->stopping))
			pthread_cond_wait(&p->idle, &p->lock);
		pthread_mutex_unlock(&p->lock);
		int64_t end_s = (int64_t)seq * ELRS_SLICE_SAMPLES;
		int64_t step_s = (int64_t)weak_step_slices * ELRS_SLICE_SAMPLES;
		int64_t min_s = (int64_t)start_seq * ELRS_SLICE_SAMPLES;

		for (int64_t ws = min_s + step_s; ws <= end_s && !atomic_load(&p->stopping); ws += step_s) {
			struct elrs_tlm_req wreqs[4];
			int nw = elrs_proto_due_weak_hops(p->proto, ws, atomic_load(&p->mode) == ELRS_MODE_TLM,
							  wreqs, 4);

			for (int wi = 0; wi < nw; wi++) {
				int ch = wreqs[wi].channel;

				if (fabs(elrs_channel_hz(ch) - p->cfg.lo_hz) + 0.5e6 > 0.45 * p->cfg.fs)
					continue;
				int64_t f_s = wreqs[wi].first_sample > min_s ? wreqs[wi].first_sample : min_s;
				struct elrs_job wjob = {
					.b = {
						.channel = ch,
						.alt = -1,
						.hint = ELRS_HINT_LORA,
						.first = f_s,
						.last = wreqs[wi].last_sample,
						.floor = elrs_detect_floor(p->det, ch),
					},
					.is_tlm_win = 1,
					.tlm_rate_id = wreqs[wi].rate_id,
				};

				elrs_detect_dc(p->det, &wjob.dc_i, &wjob.dc_q);
				enqueue_job(p, &wjob);
			}
		}
	}
	atomic_store(&p->detecting, 0);
	pthread_mutex_lock(&p->lock);
	pthread_cond_broadcast(&p->idle);
	pthread_mutex_unlock(&p->lock);
	return NULL;
}

struct elrs_pipe *elrs_pipe_new(const struct elrs_pipe_cfg *cfg, const struct elrs_ring_view *view,
				elrs_event_fn emit, void *ctx)
{
	struct elrs_pipe *p = calloc(1, sizeof(*p));
	struct elrs_detect_cfg dcfg = {
		.fs = cfg->fs, .lo_hz = cfg->lo_hz, .open_db = cfg->open_db, .strong_db = cfg->strong_db
	};

	if (!p)
		return NULL;
	p->cfg = *cfg;
	p->view = *view;
	atomic_store(&p->mode, cfg->mode);
	pthread_mutex_init(&p->lock, NULL);
	pthread_cond_init(&p->ready, NULL);
	pthread_cond_init(&p->idle, NULL);
	pthread_mutex_init(&p->fix_lock, NULL);
	pthread_mutex_init(&p->gain_lock, NULL);

	p->det = elrs_detect_new(&dcfg, on_burst, p);
	p->proto = elrs_proto_new(cfg->fs, emit, ctx);
	p->workers = calloc((size_t)cfg->workers, sizeof(*p->workers));
	if (!p->det || !p->proto || !p->workers) {
		elrs_pipe_free(p);
		return NULL;
	}
	for (int i = 0; i < cfg->workers; i++) {
		struct elrs_worker *w = &p->workers[i];

		w->p = p;
		w->id = i;
		w->ddc = elrs_ddc_new(&p->view, cfg->fs, cfg->lo_hz);
		w->lora = elrs_lora_new(&cfg->li);
		w->flrc = elrs_flrc_new(&cfg->li);
		w->buf = malloc(WORK_BUF_SAMPLES * sizeof(cf));
		if (!w->ddc || !w->lora || !w->flrc || !w->buf) {
			elrs_pipe_free(p);
			return NULL;
		}
	}
	return p;
}

void elrs_pipe_free(struct elrs_pipe *p)
{
	if (!p)
		return;
	if (p->workers) {
		for (int i = 0; i < p->cfg.workers; i++) {
			elrs_ddc_free(p->workers[i].ddc);
			elrs_lora_free(p->workers[i].lora);
			elrs_flrc_free(p->workers[i].flrc);
			free(p->workers[i].buf);
		}
		free(p->workers);
	}
	elrs_proto_free(p->proto);
	elrs_detect_free(p->det);
	pthread_mutex_destroy(&p->lock);
	pthread_cond_destroy(&p->ready);
	pthread_cond_destroy(&p->idle);
	pthread_mutex_destroy(&p->fix_lock);
	pthread_mutex_destroy(&p->gain_lock);
	free(p);
}

static void halt_workers(struct elrs_pipe *p, int workers, int join_detector)
{
	atomic_store(&p->stopping, 1);
	if (join_detector)
		pthread_join(p->detector, NULL);
	pthread_mutex_lock(&p->lock);
	p->head = p->tail;
	pthread_cond_broadcast(&p->ready);
	pthread_mutex_unlock(&p->lock);
	for (int i = 0; i < workers; i++)
		pthread_join(p->workers[i].thread, NULL);
	p->running = 0;
}

int elrs_pipe_start(struct elrs_pipe *p, uint64_t from_seq, uint64_t epoch_ns)
{
	if (!p || p->running)
		return -1;
	pthread_mutex_lock(&p->lock);
	p->head = p->tail = 0;
	p->busy = 0;
	pthread_mutex_unlock(&p->lock);
	memset(p->recent, 0, sizeof(p->recent));
	p->recent_idx = 0;
	pthread_mutex_lock(&p->fix_lock);
	memset(&p->clock, 0, sizeof(p->clock));
	p->have_utc = 0;
	pthread_mutex_unlock(&p->fix_lock);
	if (p->ever_started) {
		pthread_mutex_lock(&p->gain_lock);
		p->n_gains = p->n_gains_met = 0;
		p->less_db = 0.0f;
		memset(p->top, 0, sizeof(p->top));
		atomic_store(&p->gains_ahead, 0);
		pthread_mutex_unlock(&p->gain_lock);
		elrs_detect_reset(p->det);
	}
	p->ever_started = 1;
	atomic_store(&p->from_seq, from_seq);
	atomic_store(&p->drain_upto, 0);
	atomic_store(&p->epoch_ns, epoch_ns);
	atomic_store(&p->next_seq, from_seq);
	atomic_store(&p->stopping, 0);
	atomic_store(&p->detecting, 1);
	pthread_attr_t attr;

	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, THREAD_STACK_BYTES);
	for (int i = 0; i < p->cfg.workers; i++) {
		if (pthread_create(&p->workers[i].thread, &attr, worker_main, &p->workers[i])) {
			pthread_attr_destroy(&attr);
			halt_workers(p, i, 0);
			return -1;
		}
	}
	if (pthread_create(&p->detector, &attr, detector_main, p)) {
		pthread_attr_destroy(&attr);
		halt_workers(p, p->cfg.workers, 0);
		return -1;
	}
	pthread_attr_destroy(&attr);
	p->running = 1;
	return 0;
}

void elrs_pipe_stop(struct elrs_pipe *p)
{
	if (!p || !p->running)
		return;
	halt_workers(p, p->cfg.workers, 1);
}

void elrs_pipe_drain(struct elrs_pipe *p, uint64_t upto_seq)
{
	if (!p || !p->running)
		return;
	if (upto_seq > 0)
		atomic_store(&p->drain_upto, upto_seq);
	pthread_join(p->detector, NULL);
	pthread_mutex_lock(&p->lock);
	while (p->head != p->tail || p->busy > 0)
		pthread_cond_wait(&p->idle, &p->lock);
	atomic_store(&p->stopping, 1);
	pthread_cond_broadcast(&p->ready);
	pthread_mutex_unlock(&p->lock);
	for (int i = 0; i < p->cfg.workers; i++)
		pthread_join(p->workers[i].thread, NULL);
	p->running = 0;
}

void elrs_pipe_stats(struct elrs_pipe *p, struct elrs_pipe_stats *out)
{
	memset(out, 0, sizeof(*out));
	uint64_t next = atomic_load(&p->next_seq);
	uint64_t from = atomic_load(&p->from_seq);

	out->slices = next > from ? next - from : 0;
	out->slices_lost = atomic_load(&p->n_slices_gap);
	out->bursts = atomic_load(&p->n_bursts);
	out->bursts_shed = atomic_load(&p->n_bursts_shed);
	out->bursts_dropped = atomic_load(&p->n_bursts_dropped);
	out->bursts_lapped = atomic_load(&p->n_bursts_lapped);
	out->images = elrs_detect_images(p->det);
	out->lora_pkts = atomic_load(&p->n_lora_pkts);
	out->flrc_pkts = atomic_load(&p->n_flrc_pkts);
	out->tlm_windows = atomic_load(&p->n_tlm_windows);
	out->sync_scans = atomic_load(&p->n_sync_scans);
	out->converted = atomic_load(&p->n_converted);
	out->located = atomic_load(&p->n_located);
	out->clock_sets = atomic_load(&p->n_clock_sets);
	out->mode = atomic_load(&p->mode);
	elrs_proto_counts(p->proto, &out->packets, &out->links_locked, &out->tlm_frames,
			  &out->crsf_frames, &out->mavlink_frames, &out->active_links);
	pthread_mutex_lock(&p->lock);
	out->queued = (int)(p->tail - p->head);
	pthread_mutex_unlock(&p->lock);

	const float full = 8192.0f * 8192.0f;
	for (int ch = 0; ch < ELRS_CHANNELS; ch++) {
		float f = elrs_detect_floor(p->det, ch);

		out->floor_dbfs[ch] = f > 0.0f ? 10.0f * log10f(f / full) : -120.0f;
	}
}

int elrs_pipe_take_peak(struct elrs_pipe *p)
{
	return elrs_detect_take_peak(p->det);
}

int elrs_pipe_take_clips(struct elrs_pipe *p)
{
	return elrs_detect_take_clips(p->det);
}

int elrs_pipe_fix(struct elrs_pipe *p, int64_t at, const struct gps_fix *fix)
{
	int set = 0;

	pthread_mutex_lock(&p->fix_lock);
	p->fixes[p->n_fixes++ % FIXES_CAP] = (struct elrs_located){ .at = at, .fix = *fix };
	if (fix->utc_ns) {
		uint64_t sns = stream_ns(p, at);
		uint64_t cur = atomic_load(&p->epoch_ns) + sns;
		int64_t off = (int64_t)(fix->utc_ns - cur);

		if (fix->utc_ns >= sns) {
			if (!p->have_utc) {
				p->have_utc = 1;
				atomic_store(&p->epoch_ns, fix->utc_ns - sns);
				atomic_fetch_add(&p->n_clock_sets, 1);
				set = 1;
			} else if (gps_clock_off(&p->clock, off)) {
				atomic_store(&p->epoch_ns, fix->utc_ns - sns);
				atomic_fetch_add(&p->n_clock_sets, 1);
				set = 1;
			}
		}
	}
	pthread_mutex_unlock(&p->fix_lock);
	return set;
}

int64_t elrs_pipe_newest(struct elrs_pipe *p)
{
	return (int64_t)elrs_ring_completed(&p->view) * ELRS_SLICE_SAMPLES;
}

void elrs_pipe_gain(struct elrs_pipe *p, int64_t at, float less_db)
{
	pthread_mutex_lock(&p->gain_lock);
	p->gains[p->n_gains++ % ELRS_GAINS] = (struct elrs_gain_step){ .at = at, .less_db = less_db };
	atomic_fetch_add(&p->gains_ahead, 1);
	pthread_mutex_unlock(&p->gain_lock);
}

uint64_t elrs_pipe_time_ns(struct elrs_pipe *p, int64_t sample)
{
	return atomic_load(&p->epoch_ns) + stream_ns(p, sample);
}

void elrs_pipe_set_mode(struct elrs_pipe *p, int mode)
{
	atomic_store(&p->mode, mode ? ELRS_MODE_TLM : ELRS_MODE_ALL);
}

void elrs_pipe_set_priority(struct elrs_pipe *p, uint32_t uid45, int priority)
{
	elrs_proto_set_priority(p->proto, uid45, priority);
}

void elrs_pipe_clear_links(struct elrs_pipe *p)
{
	elrs_proto_clear(p->proto);
}

int elrs_pipe_links_json(struct elrs_pipe *p, char *dst, size_t cap)
{
	return elrs_proto_links_json(p->proto, dst, cap);
}
