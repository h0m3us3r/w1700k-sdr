// SPDX-License-Identifier: MIT
/* The sniffer's pipeline (sniff.h): from the stream ring to capture blocks.
 *
 *   detector thread   follows the ring a slice at a time (detect.c) and queues every burst when
 *                     it has ended
 *   worker threads    take a burst each: down-convert its channel (ddc.c), find and demodulate
 *                     the PPDUs in it (phy.c), and emit each frame as a block (capture.c)
 *
 * What is read. A frame's first octets say what it is, and what is done with the rest depends
 * on what was asked for (cfg.frames) and on how far behind the present its burst is when a
 * worker takes it. The ring holds 1.7 s at 160 Msps, and a burst waits in it until then:
 *
 *   under shed_s     management frames whole. Every other frame too, if all were asked for;
 *                    if not, it is passed over
 *   over shed_s      management frames whole, but not one whose transmitter sent another of
 *                    its kind within the last second: a beacon says the same thing ten times
 *                    a second. Everything else is passed over
 *   over drop_s      nothing: the radio is about to write over it
 *
 * Passing over a PPDU costs little: its header says where it ends, and the samples from its
 * first octets to there are not converted, which is nearly all of the work. With all frames
 * asked for, a PPDU passed over is still reported, with its rate, length and level, as a record
 * without data. What was not delivered for want of time is counted, and the count goes out with
 * the next block that is.
 *
 * When and where. A frame's time is the stream's: the time the stream began plus the frame's
 * place in it, counted in samples. The beginning is taken from the system's clock, and where
 * the unit's GPS receiver is read (sniff_fix) it is kept to the receiver's time instead: the
 * radio's sample clock and the receiver's drift apart by parts in a million, which is a
 * quarter of a second in some hours, and then the stream's clock is set anew. The same fixes
 * say where the unit was: the last FIXES of them are kept with the sample each came at, and a
 * frame is given the one that was the newest when it was on the air.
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

#include "sniff.h"

#define QUEUE 4096
#define THREAD_STACK_BYTES (1u << 20)
#define TAIL_S 0.034		/* seconds a frame may go on past the end of its burst */
#define REST_S 35e-6		/* less of a burst than this behind a PPDU holds no other (work()) */
#define HUNT_S 160e-6		/* mgmt mode: max preamble search window without finding a PPDU (stops
				 * 1-41 ms 40 MHz / non-Wi-Fi bursts from converting their entire payload) */
#define GAIN_SETTLE_S 0.060	/* suspend HUNT_S after a gain step while detect.c's floor adapts */
#define RECENT 64		/* PPDUs remembered, to tell one that is reported twice */
#define RECENT_NS 4000		/* two that begin this close on one channel are one */
#define HEARD 1024		/* transmitters remembered, by kind of frame (a power of two) */
#define REPEAT_NS 1000000000ull	/* behind: one frame of a kind from a transmitter in this long */
#define STREAM_CAP (1 << 16)
#define FIXES 64		/* fixes kept: the workers are up to drop_s behind the one that came last */
#define GAINS SNIFF_GAINS	/* and changes of the gain: one a second at most (main.c) */

struct job {
	struct burst b;
	float dc_i, dc_q;
};

struct worker {
	struct sniff *s;
	pthread_t thread;
	struct wifi_rx *rx;
	struct ddc *ddc;
	cf *samples;
	uint8_t *block;
	const struct job *job;		/* the burst in hand */
	int channel;			/* the channel it is being received on */
	int last_try, found;		/* no other channel is left to try; a frame has come of this one */
	int behind;			/* the burst in hand is further behind than shed_s */
	int repeat;			/* the PPDU just passed over was a repeat (peek) */
	int reported;			/* the receiver's last search ended with a PPDU, not with something
					 * that only looked like one */
	uint32_t ppdu;			/* numbers the A-MPDUs of this worker */
	int id;
};

struct heard {				/* a management frame received whole */
	uint8_t who[6], kind, used;	/* its transmitter; frame control's first octet */
	uint64_t t_ns;
};

struct located {			/* a fix, and the capture's sample it came at */
	int64_t at;
	struct gps_fix fix;
};

struct gain {			/* from sample `at` on, the gain is less_db under the full one */
	int64_t at;
	float less_db;		/* SNIFF_GAIN_UNKNOWN: by an amount not known */
};

struct sniff {
	struct sniff_cfg cfg;
	struct ring_view view;
	sniff_emit_fn emit;
	void *ctx;
	struct detect *det;
	pthread_t detector;
	struct worker *workers;
	struct job queue[QUEUE];
	unsigned int head, tail;	/* take at head, put at tail */
	pthread_mutex_t lock;
	pthread_cond_t ready, idle;
	int busy;			/* workers with a burst in hand */
	int running;			/* started and not yet stopped: its threads exist (the caller's thread) */
	atomic_int stopping, detecting;
	uint64_t from_seq;
	_Atomic uint64_t epoch_ns;	/* when the stream began */
	_Atomic uint64_t next_seq;	/* the detector's next slice */
	_Atomic uint64_t n_second_tries, n_duplicates;
	pthread_mutex_t recent_lock;	/* of the two tables that follow */
	struct { int channel; uint64_t t_ns; } recent[RECENT];	/* the PPDUs last reported */
	int recent_at;
	struct heard heard[HEARD];
	_Atomic uint64_t n_slices_gap, n_bursts, n_bursts_shed, n_bursts_dropped, n_ppdus, n_frames,
		n_bad_fcs, n_headers, n_lapped, n_queue_full, pending_drops, total_drops, n_unwanted,
		n_repeats, n_converted, n_located, n_clock_sets;
	pthread_mutex_t fix_lock;	/* of what follows */
	struct located fixes[FIXES];
	unsigned int n_fixes;		/* that have come: the newest is fixes[(n_fixes - 1) % FIXES] */
	struct gps_clock clock;
	pthread_mutex_t gain_lock;	/* of what follows */
	struct gain gains[GAINS];
	unsigned int n_gains;		/* that have come: the newest is gains[(n_gains - 1) % GAINS] */
	unsigned int n_gains_met;	/* of them, those the detector has come to */
	float less_db;			/* the gain where the detector is */
	float top[CHANNELS_MAX];	/* each channel's noise when the gain was last full; 0: not known */
	atomic_int gains_ahead;		/* n_gains - n_gains_met */
};

/* The detector comes to slice `seq`: the changes of gain that begin no later take effect. Where
 * the full gain is left, the noise it has found until here is what the channels' noise is at
 * the full gain. */
static void gains_met(struct sniff *s, uint64_t seq)
{
	pthread_mutex_lock(&s->gain_lock);
	while (s->n_gains_met < s->n_gains) {
		const struct gain *g = &s->gains[s->n_gains_met % GAINS];

		if (g->at > (int64_t)seq * SLICE_SAMPLES)
			break;
		if (s->less_db == 0 && g->less_db != 0)
			for (int ch = 1; ch < CHANNELS_MAX; ch++)
				s->top[ch] = detect_floor(s->det, ch);
		s->less_db = g->less_db;
		s->n_gains_met++;
		atomic_fetch_sub(&s->gains_ahead, 1);
	}
	pthread_mutex_unlock(&s->gain_lock);
}

/* The gain `sample` was received with, as sniff_gain was told it, and `channel`'s noise at the
 * full gain (0: not known). */
static float gain_at(struct sniff *s, int64_t sample, int channel, float *top)
{
	float less_db;

	pthread_mutex_lock(&s->gain_lock);
	/* before all that is remembered: the gain the stream began with, if all is remembered */
	less_db = s->n_gains > GAINS ? SNIFF_GAIN_UNKNOWN : 0;
	for (unsigned int back = 1; back <= GAINS && back <= s->n_gains; back++) {
		const struct gain *g = &s->gains[(s->n_gains - back) % GAINS];

		if (g->at <= sample) {
			less_db = g->less_db;
			break;
		}
	}
	*top = s->top[channel];
	pthread_mutex_unlock(&s->gain_lock);
	return less_db;
}

/* True if a gain step occurred within GAIN_SETTLE_S of `sample` (while detect.c's noise floor
 * is adapting upward and a long transition burst may contain a mid-burst Wi-Fi frame). */
static int gain_recent(struct sniff *s, int64_t sample)
{
	const int64_t window = (int64_t)(GAIN_SETTLE_S * s->cfg.fs);
	int recent = 0;

	pthread_mutex_lock(&s->gain_lock);
	for (unsigned int back = 1; back <= GAINS && back <= s->n_gains; back++) {
		const struct gain *g = &s->gains[(s->n_gains - back) % GAINS];
		int64_t diff = sample - g->at;

		if (diff >= -window && diff <= window) {
			recent = 1;
			break;
		}
	}
	pthread_mutex_unlock(&s->gain_lock);
	return recent;
}

/* A sample's time since the stream began, in nanoseconds: what the stream itself knows. */
static uint64_t stream_ns(const struct sniff *s, int64_t sample)
{
	double since = (double)(sample - (int64_t)s->from_seq * SLICE_SAMPLES) / s->cfg.fs;

	return since > 0.0 ? (uint64_t)llround(since * 1e9) : 0ull;
}

/* The fix that was the newest when `sample` was on the air, if it was not too old by then. */
static const struct gps_fix *located(struct sniff *s, int64_t sample, struct gps_fix *fix)
{
	const int64_t keeps = (int64_t)(SNIFF_FIX_KEEPS_S * s->cfg.fs);
	const struct gps_fix *found = NULL;

	pthread_mutex_lock(&s->fix_lock);
	for (unsigned int back = 1; back <= FIXES && back <= s->n_fixes; back++) {
		const struct located *l = &s->fixes[(s->n_fixes - back) % FIXES];

		if (l->at > sample)
			continue;
		if (sample - l->at <= keeps) {
			*fix = l->fix;
			found = fix;
		}
		break;
	}
	pthread_mutex_unlock(&s->fix_lock);
	return found;
}

static void put(struct worker *w, struct cap_meta *m, const uint8_t *frame, size_t len)
{
	struct sniff *s = w->s;
	uint8_t header[CAP_HEADER_MAX];
	size_t lead = capture_header(header, s->cfg.header, m);
	uint64_t dropped = atomic_exchange(&s->pending_drops, 0);
	/* Where: PPI says it in the header (capture_header); a pcapng block says it in an option,
	 * whichever header it holds; radiotap in classic pcap has no place for it at all */
	const int in_header = s->cfg.header == CAP_HEADER_PPI, option = s->cfg.format == CAP_PCAPNG;
	size_t n = capture_record(w->block, s->cfg.format, m->t_ns, header, lead, frame, len, dropped,
				  option ? m->fix : NULL);

	if (m->fix && (in_header || option))
		atomic_fetch_add(&s->n_located, 1);
	s->emit(s->ctx, w->block, n);
}

/* An A-MPDU's subframes (10.12): a delimiter of four octets before each MPDU (four reserved
 * bits, twelve of length, a CRC-8 of those sixteen, the letter N), padded to four octets. A
 * delimiter is believed when its signature is there, its length fits, and either its own CRC
 * holds or the MPDU it announces has a good FCS. */
static void subframes(struct worker *w, struct cap_meta *m, const uint8_t *psdu, size_t len)
{
	struct sniff *s = w->s;
	size_t at = 0, held_at = 0, held_len = 0;
	int held = 0, held_crc_ok = 0, held_bad = 0;
	uint8_t held_crc = 0;

	m->ampdu = 1;
	m->ampdu_ref = (uint32_t)w->id << 28 | (++w->ppdu & 0x0fffffffu);
	while (at + 4 <= len) {
		const uint8_t *d = psdu + at;
		size_t mlen = (size_t)(d[0] >> 4) | (size_t)d[1] << 4;
		uint8_t bits[16], crc = 0;
		int crc_ok, good;

		for (int i = 0; i < 16; i++)
			bits[i] = (uint8_t)(d[i >> 3] >> (i & 7) & 1);
		for (int i = 0; i < 8; i++)
			crc |= (uint8_t)((wifi_crc8(bits, 16) >> (7 - i) & 1) << i);	/* c7 is sent first */
		crc_ok = crc == d[2];
		good = d[3] == 0x4e && mlen >= 14 && at + 4 + mlen <= len &&
		       (crc_ok || wifi_fcs_ok(d + 4, mlen));
		if (!good) {
			at += 4;
			continue;
		}
		if (held) {	/* the one before was not the last */
			m->ampdu_last = 0;
			m->delim_crc_ok = held_crc_ok;
			m->delim_crc = held_crc;
			m->fcs_bad = held_bad;
			put(w, m, psdu + held_at, held_len);
		}
		held_bad = !wifi_fcs_ok(d + 4, mlen);
		atomic_fetch_add(held_bad ? &s->n_bad_fcs : &s->n_frames, 1);
		held = !held_bad || s->cfg.bad_fcs;
		held_at = at + 4;
		held_len = mlen;
		held_crc_ok = crc_ok;
		held_crc = d[2];
		at = (at + 4 + mlen + 3) & ~(size_t)3;
	}
	if (held) {
		m->ampdu_last = 1;
		m->delim_crc_ok = held_crc_ok;
		m->delim_crc = held_crc;
		m->fcs_bad = held_bad;
		put(w, m, psdu + held_at, held_len);
	}
}

/* The same PPDU twice: two bursts can cover one frame (a strong frame's edge opens a burst of
 * its own on the channel beside it, which is then tried on the right channel as well). A frame
 * is known by its channel and where it began in the stream; no two begin within microseconds
 * of each other on one channel. Returns 1 for one that has been seen. */
static int seen_before(struct sniff *s, int channel, uint64_t t_ns)
{
	int seen = 0;

	pthread_mutex_lock(&s->recent_lock);
	for (int i = 0; i < RECENT && !seen; i++)
		seen = s->recent[i].channel == channel &&
		       (s->recent[i].t_ns > t_ns ? s->recent[i].t_ns - t_ns : t_ns - s->recent[i].t_ns) < RECENT_NS;
	if (!seen) {
		s->recent[s->recent_at].channel = channel;
		s->recent[s->recent_at].t_ns = t_ns;
		s->recent_at = (s->recent_at + 1) % RECENT;
	}
	pthread_mutex_unlock(&s->recent_lock);
	return seen;
}

/* A management frame, by the first octet of its frame control: protocol version 0, type 0. An
 * A-MPDU's octets begin with a delimiter and it carries data. */
static int management(const struct wifi_ppdu *p, const uint8_t *octets)
{
	return !(p->format == WIFI_FMT_HT_MF && p->aggregation) && (octets[0] & 0x0f) == 0;
}

/* Has the transmitter of this frame (WIFI_PEEK octets or more of it) sent one of its kind that
 * was received whole within REPEAT_NS of t_ns, the stream's time? With `note`, this is such a
 * frame, and is the one remembered: a table of one entry a place, where a newcomer takes the
 * place of whoever was there, and a transmitter that lost its place is simply heard again. */
static int heard(struct sniff *s, const uint8_t *octets, uint64_t t_ns, uint64_t window_ns, int note)
{
	const uint8_t *who = octets + 10;
	unsigned int h = octets[0];
	struct heard *e;
	int recent;

	for (int i = 0; i < 6; i++)
		h = h * 31 + who[i];
	e = &s->heard[h & (HEARD - 1)];
	pthread_mutex_lock(&s->recent_lock);
	recent = e->used && e->kind == octets[0] && !memcmp(e->who, who, 6) &&
		 (e->t_ns > t_ns ? e->t_ns - t_ns : t_ns - e->t_ns) < window_ns;
	if (note) {
		memcpy(e->who, who, 6);
		e->kind = octets[0];
		e->used = 1;
		e->t_ns = t_ns;
	}
	pthread_mutex_unlock(&s->recent_lock);
	return recent;
}

/* Pre-PSDU short-circuit before demodulating HT-LTF / data symbols / Viterbi:
 * HT A-MPDUs always carry data, and any PSDU < 28 bytes (24-byte MAC header + 4-byte FCS, such as
 * 14-byte ACK/CTS or 20-byte RTS/PS-Poll) cannot be an 802.11 management frame. */
static int header_peek(void *ctx, const struct wifi_ppdu *p)
{
	struct worker *w = ctx;
	struct sniff *s = w->s;

	w->repeat = 0;
	if (p->length < 28 && s->cfg.frames == SNIFF_FRAMES_MGMT)
		return WIFI_WHY_UNWANTED;
	if (p->format == WIFI_FMT_DSSS && !w->last_try)
		return 0;
	if ((p->format == WIFI_FMT_HT_MF && p->aggregation) || p->length < 28)
		return s->cfg.frames == SNIFF_FRAMES_ALL ? WIFI_WHY_SHED : WIFI_WHY_UNWANTED;
	return 0;
}

/* Is the rest of this PSDU wanted (wifi.h)? Asked when only management frames are, or when the
 * burst is behind. */
static int peek(void *ctx, const struct wifi_ppdu *p, const uint8_t *head)
{
	struct worker *w = ctx;
	struct sniff *s = w->s;

	w->repeat = 0;
	/* In wardriving beacon-dedup mode, a Beacon (subtype 8, FC byte 0 == 0x80) whose 6-byte
	 * transmitter address already delivered a valid-FCS beacon within beacon_dedup_s is skipped
	 * before demodulating the remaining ~2 ms of 1 Mbit/s DSSS payload. Probe requests/responses,
	 * auth/assoc, and every AP's first beacon are never deduplicated. */
	if (s->cfg.frames == SNIFF_FRAMES_MGMT && s->cfg.beacon_dedup_s > 0.0 &&
	    (head[0] & 0xfcu) == 0x80u &&
	    heard(s, head, stream_ns(s, ddc_input_of(w->ddc, p->start)),
		  (uint64_t)(s->cfg.beacon_dedup_s * 1e9), 0))
		return WIFI_WHY_UNWANTED;
	/* A DSSS header can be read five megahertz off its channel and the octets behind it not:
	 * while the burst has another channel to try, the FCS is what says (on_ppdu). */
	if (p->format == WIFI_FMT_DSSS && !w->last_try)
		return 0;
	if (!management(p, head))
		return s->cfg.frames == SNIFF_FRAMES_ALL ? WIFI_WHY_SHED : WIFI_WHY_UNWANTED;
	if (w->behind && heard(s, head, stream_ns(s, ddc_input_of(w->ddc, p->start)), REPEAT_NS, 0)) {
		w->repeat = 1;
		return WIFI_WHY_SHED;
	}
	return 0;
}

static void on_ppdu(void *ctx, const struct wifi_ppdu *p, const uint8_t *psdu)
{
	struct worker *w = ctx;
	struct sniff *s = w->s;
	const struct burst *b = &w->job->b;
	const float full = 8192.0f * 8192.0f;
	const float ch_floor = (w->channel == b->channel || b->alt_floor <= 0) ? b->floor : b->alt_floor;
	const int64_t first = ddc_input_of(w->ddc, p->start);
	const uint64_t epoch = atomic_load(&s->epoch_ns), since = stream_ns(s, first);
	struct gps_fix fix;
	struct cap_meta m = {
		.p = p,
		.t_ns = epoch + since,
		.t_mpdu_ns = epoch + stream_ns(s, ddc_input_of(w->ddc, p->psdu_start)),
		.freq_hz = wifi_channel_hz(w->channel),
		.sig_dbfs = 10.0f * log10f(p->power / full + 1e-20f),
		.noise_dbfs = 10.0f * log10f(ch_floor / full + 1e-20f),
	};

	float top, less_db = gain_at(s, first, w->channel, &top);

	/* In dBm. By the calibration, if one was given and the gain is known: full scale is as
	 * much more as the gain is less. Else by the noise: how far the frame is over the noise of
	 * the receiver's front end is measured, and that noise is much the same from one receiver
	 * to the next; so the frame is that far over what it is taken to be. The front end's noise
	 * is all of the channel's at the full gain, and at a lower one what it was at the full
	 * gain, as much lower (sniff_gain). The channel's noise is said the same way: the figure
	 * itself, or more where there is more than the front end's. */
	if (s->cfg.have_cal && less_db >= 0) {
		m.have_dbm = 1;
		m.sig_dbm = m.sig_dbfs + s->cfg.cal_db + less_db;
		m.noise_dbm = m.noise_dbfs + s->cfg.cal_db + less_db;
	} else if (s->cfg.have_noise && ch_floor > 0) {
		float own = ch_floor;

		if (less_db > 0 && top > 0)
			own = fminf(own, top * powf(10.0f, -less_db / 10.0f));
		m.have_dbm = 1;
		m.sig_dbm = s->cfg.noise_dbm + 10.0f * log10f(p->power / own + 1e-20f);
		m.noise_dbm = s->cfg.noise_dbm + 10.0f * log10f(ch_floor / own);
	}
	w->reported = 1;
	/* A DSSS header can be read five megahertz off its channel, and its frame then not: where
	 * the burst has a second channel to try, a frame that does not check is left to that try. */
	if (p->format != WIFI_FMT_DSSS || p->why == WIFI_WHY_SHED || p->why == WIFI_WHY_UNWANTED ||
	    (psdu && wifi_fcs_ok(psdu, p->length)))
		w->found = 1;
	else if (!w->last_try)
		return;
	if (seen_before(s, w->channel, since)) {
		atomic_fetch_add(&s->n_duplicates, 1);
		return;
	}
	atomic_fetch_add(&s->n_ppdus, 1);
	if (s->cfg.verbose)
		fprintf(stderr, "  ppdu ch %d at %.6f s: format %d why %d rate %.1f mcs %d len %u snr %.1f dB cfo %.0f Hz\n",
			w->channel, (double)m.t_ns / 1e9, p->format, p->why, p->rate_500k / 2.0, p->mcs, p->length,
			(double)p->snr_db, (double)p->cfo_hz);
	if (!psdu) {
		if (p->why == WIFI_WHY_UNWANTED) {
			atomic_fetch_add(&s->n_unwanted, 1);
			return;
		}
		atomic_fetch_add(&s->n_headers, 1);
		if (p->why == WIFI_WHY_SHED) {
			atomic_fetch_add(&s->pending_drops, 1);
			atomic_fetch_add(&s->total_drops, 1);
			if (w->repeat)
				atomic_fetch_add(&s->n_repeats, 1);
		}
		if (s->cfg.frames == SNIFF_FRAMES_ALL && s->cfg.phy_records && s->cfg.header == CAP_HEADER_RADIOTAP) {
			m.zero_len = 1;
			m.fix = located(s, first, &fix);
			put(w, &m, NULL, 0);
		}
		return;
	}
	/* Read whole without having been asked about: too short to pass over, or DSSS on a channel
	 * that was still in doubt. */
	if (s->cfg.frames == SNIFF_FRAMES_MGMT && !management(p, psdu)) {
		atomic_fetch_add(&s->n_unwanted, 1);
		return;
	}
	m.fix = located(s, first, &fix);
	if (p->format == WIFI_FMT_HT_MF && p->aggregation) {
		subframes(w, &m, psdu, p->length);
		return;
	}
	m.fcs_bad = !wifi_fcs_ok(psdu, p->length);
	atomic_fetch_add(m.fcs_bad ? &s->n_bad_fcs : &s->n_frames, 1);
	if (!m.fcs_bad && p->length >= WIFI_PEEK && management(p, psdu))
		heard(s, psdu, since, REPEAT_NS, 1);
	if (!m.fcs_bad || s->cfg.bad_fcs)
		put(w, &m, psdu, p->length);
}

static void work(struct worker *w, const struct job *job)
{
	struct sniff *s = w->s;
	struct wifi_cfg cfg = { 0 };
	double behind = (double)((int64_t)ring_completed(&s->view) * SLICE_SAMPLES - job->b.first) / s->cfg.fs;

	if (behind > s->cfg.drop_s) {
		atomic_fetch_add(&s->n_bursts_dropped, 1);
		atomic_fetch_add(&s->pending_drops, 1);
		atomic_fetch_add(&s->total_drops, 1);
		return;
	}
	w->behind = behind > s->cfg.shed_s;
	if (w->behind)
		atomic_fetch_add(&s->n_bursts_shed, 1);
	if (w->behind || s->cfg.frames == SNIFF_FRAMES_MGMT) {
		cfg.peek = peek;
		cfg.header_peek = header_peek;
	}
	if (s->cfg.verbose)
		fprintf(stderr, "burst ch %d (else %d) samples %lld..%lld (%.1f us) %.1f dB over the noise\n", job->b.channel,
			job->b.alt, (long long)job->b.first, (long long)job->b.last,
			(double)(job->b.last - job->b.first) / s->cfg.fs * 1e6,
			10.0 * log10((double)job->b.power / ((double)job->b.floor + 1e-12)));
	w->job = job;
	w->found = 0;
	/* On the burst's channel; and where its power lay between two and that gave no frame, on
	 * the other (detect.c). Skip speculative second tries when behind or (in mgmt mode) on
	 * weak noise/skirt bursts (<7 dB over noise floor) that rarely decode on either channel. */
	const int try_alt = !w->behind && job->b.alt &&
			    (s->cfg.frames != SNIFF_FRAMES_MGMT || job->b.power >= 5.0f * job->b.floor);

	for (int try = 0; try < (try_alt ? 2 : 1) && !w->found; try++) {
		struct cstream cs = { .buf = w->samples, .cap = STREAM_CAP, .fill = ddc_fill, .skip = ddc_skip,
				      .ctx = w->ddc };
		int64_t at = 0;

		w->channel = try ? job->b.alt : job->b.channel;
		if (!w->channel)
			break;
		w->last_try = try || !try_alt;
		cfg.carrier_hz = wifi_channel_hz(w->channel);
		/* Preambles are looked for within the burst. A frame found there is read to where its
		 * header says it ends, as far as the longest one goes (4095 octets at 1 Mbit/s). */
		ddc_start(w->ddc, w->channel, job->b.first, job->b.last + (int64_t)(TAIL_S * s->cfg.fs), job->dc_i,
			  job->dc_q);
		{
			const int64_t burst_end = ddc_stream_of(w->ddc, job->b.last);
			const int cap_hunt = s->cfg.frames == SNIFF_FRAMES_MGMT && !gain_recent(s, job->b.first);
			const int64_t hunt_span = (int64_t)((try ? (HUNT_S * 0.5) : HUNT_S) * WIFI_FS);
			int64_t hunt_end = ddc_stream_of(w->ddc, job->b.first) + hunt_span;

			cs.search_end = (cap_hunt && hunt_end < burst_end) ? hunt_end : burst_end;
			while (at >= 0) {
				w->reported = 0;
				at = wifi_receive(w->rx, &cs, at, &cfg, on_ppdu, w);
				/* The search goes on from `at` and not back: letting go of what lies before it is
				 * what lets the stream pass over a PPDU that was not read to its end, instead of
				 * converting its samples to throw them away. (The DSSS receiver reads a few
				 * samples before the symbol it is given.) */
				cs_release(&cs, at - 64);
				/* A burst ends two looks after the last one that saw it (detect.c): 12 to 26 us
				 * after its last PPDU. Had another followed that one, a SIFS later and 24 us
				 * long at the least, it would end 46 us or more after it. With less left behind
				 * a PPDU than lies between the two there is nothing more to find, and looking
				 * for it would convert the samples behind every burst. */
				if (at >= 0 && w->reported) {
					if (burst_end - at <= (int64_t)(REST_S * WIFI_FS))
						break;
					if (cap_hunt) {
						hunt_end = at + hunt_span;
						cs.search_end = hunt_end < burst_end ? hunt_end : burst_end;
					}
				}
			}
		}
		atomic_fetch_add(&s->n_converted, (uint64_t)ddc_converted(w->ddc));
		if (try)
			atomic_fetch_add(&s->n_second_tries, 1);
		if (ddc_lapped(w->ddc))
			break;
	}
	if (ddc_lapped(w->ddc)) {
		atomic_fetch_add(&s->n_lapped, 1);
		atomic_fetch_add(&s->pending_drops, 1);
		atomic_fetch_add(&s->total_drops, 1);
	}
}

static void *worker_main(void *arg)
{
	struct worker *w = arg;
	struct sniff *s = w->s;

	setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 0);
	for (;;) {
		struct job job;

		pthread_mutex_lock(&s->lock);
		while (s->head == s->tail && !atomic_load(&s->stopping))
			pthread_cond_wait(&s->ready, &s->lock);
		if (s->head == s->tail) {
			pthread_mutex_unlock(&s->lock);
			return NULL;
		}
		job = s->queue[s->head++ % QUEUE];
		s->busy++;
		pthread_mutex_unlock(&s->lock);
		work(w, &job);
		pthread_mutex_lock(&s->lock);
		s->busy--;
		pthread_cond_broadcast(&s->idle);
		pthread_mutex_unlock(&s->lock);
	}
}

static void on_burst(void *ctx, const struct burst *b)
{
	struct sniff *s = ctx;

	atomic_fetch_add(&s->n_bursts, 1);
	pthread_mutex_lock(&s->lock);
	if (s->tail - s->head >= QUEUE) {
		/* the oldest is the one the ring gives up first */
		s->head++;
		atomic_fetch_add(&s->n_queue_full, 1);
		atomic_fetch_add(&s->pending_drops, 1);
		atomic_fetch_add(&s->total_drops, 1);
	}
	s->queue[s->tail % QUEUE].b = *b;
	detect_dc(s->det, &s->queue[s->tail % QUEUE].dc_i, &s->queue[s->tail % QUEUE].dc_q);
	s->tail++;
	pthread_cond_signal(&s->ready);
	pthread_mutex_unlock(&s->lock);
}

static void *detector_main(void *arg)
{
	struct sniff *s = arg;
	const struct timespec nap = { .tv_nsec = 200000 };
	uint64_t seq = s->from_seq, room = s->view.n_slices - s->view.slots - 64;
	const uint32_t n_slices = s->view.n_slices;

	setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10);
	while (atomic_load_explicit(&s->detecting, memory_order_relaxed)) {
		uint64_t done = ring_completed(&s->view);

		if (seq >= done) {
			nanosleep(&nap, NULL);
			continue;
		}
		if (done - seq > room) {
			/* lapped: what lay between is gone */
			atomic_fetch_add(&s->n_slices_gap, done - seq - room / 2);
			detect_slice(s->det, seq, NULL);
			seq = done - room / 2;
		}
		uint64_t end = done - seq > 32 ? seq + 32 : done;

		for (; seq < end; seq++) {
			if (atomic_load_explicit(&s->gains_ahead, memory_order_relaxed))
				gains_met(s, seq);
			if (seq + 1 < end) {
				const uint8_t *nxt = s->view.slices + ((seq + 1) % n_slices) * (uint64_t)SLICE_BYTES;

				__builtin_prefetch(nxt, 0, 0);
				__builtin_prefetch(nxt + 64, 0, 0);
				__builtin_prefetch(nxt + 128, 0, 0);
				__builtin_prefetch(nxt + 192, 0, 0);
			}
			const uint32_t slot = (uint32_t)(seq % n_slices);
			const uint32_t *words = (((s->view.ctrl[slot] >> 16) & 0x3fffu) == SLICE_BYTES)
				? (const uint32_t *)(const void *)(s->view.slices + (uint64_t)slot * SLICE_BYTES)
				: NULL;

			detect_slice(s->det, seq, words);
		}
		atomic_store_explicit(&s->next_seq, seq, memory_order_release);
	}
	return NULL;
}

struct sniff *sniff_new(const struct sniff_cfg *cfg, const struct ring_view *view, sniff_emit_fn emit, void *ctx)
{
	struct detect_cfg dc = { .fs = cfg->fs, .lo_hz = cfg->lo_hz, .channels = cfg->channels,
				 .open_db = cfg->open_db, .strong_db = cfg->strong_db };
	struct sniff *s = calloc(1, sizeof(*s));

	if (!s)
		return NULL;
	s->cfg = *cfg;
	s->view = *view;
	s->emit = emit;
	s->ctx = ctx;
	pthread_mutex_init(&s->lock, NULL);
	pthread_mutex_init(&s->recent_lock, NULL);
	pthread_mutex_init(&s->fix_lock, NULL);
	pthread_mutex_init(&s->gain_lock, NULL);
	pthread_cond_init(&s->ready, NULL);
	pthread_cond_init(&s->idle, NULL);
	s->det = detect_new(&dc, on_burst, s);
	s->workers = calloc((size_t)cfg->workers, sizeof(*s->workers));
	for (int i = 0; s->workers && i < cfg->workers; i++) {
		struct worker *w = &s->workers[i];

		w->s = s;
		w->id = i;
		w->rx = wifi_rx_new();
		w->ddc = ddc_new(&s->view, cfg->fs, cfg->lo_hz);
		w->samples = malloc(STREAM_CAP * sizeof(cf));
		w->block = malloc(CAP_BLOCK_MAX);
		if (!w->rx || !w->ddc || !w->samples || !w->block)
			s->det = (detect_free(s->det), NULL);
	}
	if (!s->det || !s->workers) {
		sniff_free(s);
		return NULL;
	}
	return s;
}

/* The detector and the first `workers` workers ended and joined, and what was queued forgotten:
 * it is of a stream that has ended. */
static void halt(struct sniff *s, int workers)
{
	atomic_store(&s->detecting, 0);
	pthread_join(s->detector, NULL);
	pthread_mutex_lock(&s->lock);
	s->head = s->tail;
	atomic_store(&s->stopping, 1);
	pthread_cond_broadcast(&s->ready);
	pthread_mutex_unlock(&s->lock);
	for (int i = 0; i < workers; i++)
		pthread_join(s->workers[i].thread, NULL);
	detect_reset(s->det);
}

int sniff_start(struct sniff *s, uint64_t from_seq, uint64_t epoch_ns)
{
	s->from_seq = from_seq;
	pthread_mutex_lock(&s->fix_lock);
	atomic_store(&s->epoch_ns, epoch_ns);
	s->clock = (struct gps_clock){ 0 };
	pthread_mutex_unlock(&s->fix_lock);
	/* what the two tables remember is of a stream that has ended, and in its time */
	memset(s->recent, 0, sizeof(s->recent));
	memset(s->heard, 0, sizeof(s->heard));
	atomic_store(&s->next_seq, from_seq);
	atomic_store(&s->stopping, 0);
	atomic_store(&s->detecting, 1);
	s->head = s->tail = 0;
	pthread_attr_t attr;

	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, THREAD_STACK_BYTES);
	if (pthread_create(&s->detector, &attr, detector_main, s)) {
		pthread_attr_destroy(&attr);
		return -1;
	}
	for (int i = 0; i < s->cfg.workers; i++)
		if (pthread_create(&s->workers[i].thread, &attr, worker_main, &s->workers[i])) {
			/* All of it or none: a receiver that has not started has no thread left
			 * running, and none that anybody still has to join. */
			pthread_attr_destroy(&attr);
			halt(s, i);
			return -1;
		}
	pthread_attr_destroy(&attr);
	s->running = 1;
	return 0;
}

void sniff_drain(struct sniff *s, uint64_t upto_seq)
{
	const struct timespec nap = { .tv_nsec = 1000000 };

	if (!s->running)
		return;
	s->running = 0;
	while (atomic_load(&s->next_seq) < upto_seq)
		nanosleep(&nap, NULL);
	/* a burst still open at the end is closed by a slice that holds nothing */
	atomic_store(&s->detecting, 0);
	pthread_join(s->detector, NULL);
	detect_slice(s->det, upto_seq, NULL);
	pthread_mutex_lock(&s->lock);
	while (s->head != s->tail || s->busy)
		pthread_cond_wait(&s->idle, &s->lock);
	atomic_store(&s->stopping, 1);
	pthread_cond_broadcast(&s->ready);
	pthread_mutex_unlock(&s->lock);
	for (int i = 0; i < s->cfg.workers; i++)
		pthread_join(s->workers[i].thread, NULL);
}

int sniff_take_peak(struct sniff *s)
{
	return detect_take_peak(s->det);
}

int sniff_take_clips(struct sniff *s)
{
	return detect_take_clips(s->det);
}

void sniff_set_channels(struct sniff *s, uint16_t channels)
{
	detect_set_channels(s->det, channels);
}

int sniff_fix(struct sniff *s, int64_t at, const struct gps_fix *fix)
{
	int set = 0;

	pthread_mutex_lock(&s->fix_lock);
	s->fixes[s->n_fixes++ % FIXES] = (struct located){ .at = at, .fix = *fix };
	if (fix->utc_ns) {
		const uint64_t epoch = atomic_load(&s->epoch_ns);
		const int64_t off = (int64_t)(fix->utc_ns - (epoch + stream_ns(s, at)));

		if (gps_clock_off(&s->clock, off)) {
			atomic_store(&s->epoch_ns, epoch + (uint64_t)off);
			atomic_fetch_add(&s->n_clock_sets, 1);
			set = 1;
		}
	}
	pthread_mutex_unlock(&s->fix_lock);
	return set;
}

void sniff_gain(struct sniff *s, int64_t at, float less_db)
{
	pthread_mutex_lock(&s->gain_lock);
	s->gains[s->n_gains++ % GAINS] = (struct gain){ .at = at, .less_db = less_db };
	atomic_fetch_add(&s->gains_ahead, 1);
	pthread_mutex_unlock(&s->gain_lock);
}

int64_t sniff_newest(struct sniff *s)
{
	return (int64_t)ring_completed(&s->view) * SLICE_SAMPLES;
}

uint64_t sniff_time_ns(struct sniff *s, int64_t sample)
{
	return atomic_load(&s->epoch_ns) + stream_ns(s, sample);
}

void sniff_stop(struct sniff *s)
{
	/* Only what was started: the threads of a receiver that is not running are not there to
	 * be joined (never made, or joined already). */
	if (!s->running)
		return;
	s->running = 0;
	halt(s, s->cfg.workers);
	pthread_mutex_lock(&s->gain_lock);
	s->n_gains = s->n_gains_met = 0;
	s->less_db = 0;
	memset(s->top, 0, sizeof(s->top));
	atomic_store(&s->gains_ahead, 0);
	pthread_mutex_unlock(&s->gain_lock);
}

void sniff_free(struct sniff *s)
{
	if (!s)
		return;
	for (int i = 0; s->workers && i < s->cfg.workers; i++) {
		wifi_rx_free(s->workers[i].rx);
		ddc_free(s->workers[i].ddc);
		free(s->workers[i].samples);
		free(s->workers[i].block);
	}
	free(s->workers);
	detect_free(s->det);
	pthread_mutex_destroy(&s->lock);
	pthread_mutex_destroy(&s->recent_lock);
	pthread_mutex_destroy(&s->fix_lock);
	pthread_mutex_destroy(&s->gain_lock);
	pthread_cond_destroy(&s->ready);
	pthread_cond_destroy(&s->idle);
	free(s);
}

void sniff_stats(struct sniff *s, struct sniff_stats *out)
{
	out->slices = atomic_load(&s->next_seq) - s->from_seq;
	out->slices_lost = atomic_load(&s->n_slices_gap);
	out->bursts = atomic_load(&s->n_bursts);
	out->images = detect_images(s->det);
	out->second_tries = atomic_load(&s->n_second_tries);
	out->duplicates = atomic_load(&s->n_duplicates);
	out->bursts_shed = atomic_load(&s->n_bursts_shed);
	out->bursts_dropped = atomic_load(&s->n_bursts_dropped) + atomic_load(&s->n_queue_full) +
			      atomic_load(&s->n_lapped);
	out->ppdus = atomic_load(&s->n_ppdus);
	out->headers_only = atomic_load(&s->n_headers);
	out->frames = atomic_load(&s->n_frames);
	out->bad_fcs = atomic_load(&s->n_bad_fcs);
	out->unwanted = atomic_load(&s->n_unwanted);
	out->repeats = atomic_load(&s->n_repeats);
	out->dropped = atomic_load(&s->total_drops);
	out->converted = atomic_load(&s->n_converted);
	out->located = atomic_load(&s->n_located);
	out->clock_sets = atomic_load(&s->n_clock_sets);
	pthread_mutex_lock(&s->lock);
	out->queued = (int)(s->tail - s->head) + s->busy;
	pthread_mutex_unlock(&s->lock);
	for (int ch = 1; ch < CHANNELS_MAX; ch++)
		out->floor_dbfs[ch] = 10.0f * log10f(detect_floor(s->det, ch) / (8192.0f * 8192.0f) + 1e-20f);
}
