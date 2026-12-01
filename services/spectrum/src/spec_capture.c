// SPDX-License-Identifier: MIT
/*
 * Isolated spectrum capture backend:
 *   1. Hardware mode: locked-WM one-shot ICAP0 SYSRAM window capture
 *      (0x00464000..0x00464fff + 0x00466000..0x00466fff = 2048 path-0 samples
 *      per trigger, repeated back-to-back without retune for up to 8192 samples),
 *      permitted by firmware/stream/guard.h with zero firmware or kernel edits.
 *   2. Demo mode (--demo): fast phasor-recurrence synthetic 2.4 / 5 / 6 GHz IQ
 *      generator for host unit tests, offline UI development, and zero-PII screenshots.
 */
#define _GNU_SOURCE
#include <math.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "hw/mt7996/cap_route.h"
#include "hw/mt7996/icap.h"
#include "hw/mt7996/iq_format.h"
#include "hw/mt7996/probe_page.h"
#include "radio.h"
#include "spectrum.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define CTL_IOCTL_WORDS 64u
#define CTL_STATE_WORDS 12u

static uint64_t cap_mono_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static int ctl_wr(const struct radio_io *io, const uint32_t *addr, const uint32_t *val, unsigned int n)
{
	for (unsigned int at = 0; at < n; at += CTL_IOCTL_WORDS) {
		unsigned int k = n - at < CTL_IOCTL_WORDS ? n - at : CTL_IOCTL_WORDS;
		int rc = io->ctl(io->ctx, addr + at, val + at, (int)k, 0, NULL, 0);

		if (rc)
			return rc;
	}
	return 0;
}

static int ctl_rd(const struct radio_io *io, uint32_t addr, uint32_t *out, unsigned int n)
{
	for (unsigned int at = 0; at < n; at += CTL_IOCTL_WORDS) {
		unsigned int k = n - at < CTL_IOCTL_WORDS ? n - at : CTL_IOCTL_WORDS;
		int rc = io->ctl(io->ctx, NULL, NULL, 0, addr + 4u * at, out + at, (int)k);

		if (rc)
			return rc;
	}
	return 0;
}

/* Fast CTL program executor supporting adaptive poll_us (150 us Eco down to 0 us
 * sched_yield in Max mode) and CLEANUP jump targets so ICAP0 + SYSRAM grant always release. */
static int ctl_exec(const struct radio_io *io, uint32_t poll_us, const uint32_t (*ops)[4], unsigned int n,
		    uint32_t cleanup, uint32_t *res, unsigned int n_res, char *err, size_t err_cap)
{
	uint32_t st[CTL_STATE_WORDS];
	uint32_t addr[4 * MT7996_PROBE_CTL_MAX];
	uint32_t val[4 * MT7996_PROBE_CTL_MAX];
	uint32_t tail_a[3], tail_v[3];
	uint32_t req;

	if (!n || n > MT7996_PROBE_CTL_MAX) {
		snprintf(err, err_cap, "ctl_exec: bad op count %u", n);
		return -1;
	}
	if (ctl_rd(io, MT7996_PROBE_CTL_REQ, st, CTL_STATE_WORDS)) {
		snprintf(err, err_cap, "ctl_exec: read mailbox state failed");
		return -1;
	}
	if (st[0] != st[1]) {
		snprintf(err, err_cap, "ctl_exec: program already running (%u != %u)", st[0], st[1]);
		return -1;
	}
	for (unsigned int k = 0; k < n; k++) {
		for (unsigned int i = 0; i < 4; i++) {
			addr[4 * k + i] = MT7996_PROBE_CTL_OP(k) + 4u * i;
			val[4 * k + i] = ops[k][i];
		}
	}
	if (ctl_wr(io, addr, val, 4u * n)) {
		snprintf(err, err_cap, "ctl_exec: write ops failed");
		return -1;
	}
	req = st[0] + 1u ? st[0] + 1u : 1u;
	tail_a[0] = MT7996_PROBE_CTL_COUNT;
	tail_v[0] = n;
	tail_a[1] = MT7996_PROBE_CTL_CLEANUP;
	tail_v[1] = cleanup;
	tail_a[2] = MT7996_PROBE_CTL_REQ;
	tail_v[2] = req;
	if (ctl_wr(io, tail_a, tail_v, 3)) {
		snprintf(err, err_cap, "ctl_exec: post req failed");
		return -1;
	}
	uint64_t deadline = cap_mono_us() + 500000ull;

	for (;;) {
		if (ctl_rd(io, MT7996_PROBE_CTL_REQ, st, 4)) {
			snprintf(err, err_cap, "ctl_exec: poll mailbox failed");
			return -1;
		}
		if (st[1] == req) {
			uint32_t status = st[2];

			if (status) {
				snprintf(err, err_cap, "ctl_exec: op %u failed (code %u)",
					 status >> 8, status & 0xffu);
				return -1;
			}
			if (res && n_res) {
				if (ctl_rd(io, MT7996_PROBE_CTL_RES(0), res, n_res)) {
					snprintf(err, err_cap, "ctl_exec: read results failed");
					return -1;
				}
			}
			return 0;
		}
		if (cap_mono_us() >= deadline)
			break;
		if (poll_us > 0u)
			usleep(poll_us);
		else
			sched_yield();
	}
	snprintf(err, err_cap, "ctl_exec: timeout waiting for ack %u", req);
	return -1;
}

void spec_capture_init(struct spec_capture *cap, const struct radio_io *io, int demo)
{
	memset(cap, 0, sizeof(*cap));
	cap->io = io;
	cap->demo = demo;
	cap->cur_band = 0xffffffffu;
	cap->rng_state = 0x51a7c321u;
	cap->cur_gain.agc = 1;
	cap->cur_gain.lna = 4;
	cap->cur_gain.lpf = 9;
	cap->poll_us = 150u;
	cap->settle_us = 400u;
}

int spec_capture_set_gain(struct spec_capture *cap, struct spec_gain gain, char *err, size_t err_cap)
{
	cap->cur_gain = gain;
	cap->gain_applied = 1;
	if (cap->demo || !cap->io)
		return 0;
	for (uint32_t b = 0; b < SPEC_NUM_BANDS; b++) {
		struct radio_err re = { "" };
		uint32_t a1 = gain.agc ? MT7996_PROBE_CTL_RF_GAIN_AGC : (uint32_t)gain.lna;
		uint32_t a2 = gain.agc ? 0u : (uint32_t)gain.lpf;

		if (radio_rf(cap->io, MT7996_PROBE_CTL_RF_GAIN, b, a1, a2, NULL, &re) < 0) {
			snprintf(err, err_cap, "gain band %u: %s", b, re.text);
			return -1;
		}
	}
	return 0;
}

/* ---- Demo / synthetic IQ generator (for unit tests & offline UI testing) --------------------- */
static inline uint32_t xorshift32(uint32_t *s)
{
	uint32_t x = *s;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*s = x;
	return x;
}

static inline float rand_gauss(uint32_t *s)
{
	/* Irwin-Hall approx: sum of 4 uniforms in [-1, 1], variance ~1.33 -> scale 0.866. */
	float sum = 0.0f;

	for (int k = 0; k < 4; k++) {
		float u = (float)(xorshift32(s) & 0xffffu) * (1.0f / 32768.0f) - 1.0f;

		sum += u;
	}
	return sum * 0.866f;
}

struct demo_sig {
	double center_mhz;
	double bw_mhz;
	float amp;
	int duty_mod;     /* 0 = steady, >0 = bursty */
	int duty_phase;
};

struct demo_tone {
	float pr, pi;     /* current complex phasor */
	float dr, di;     /* per-sample rotation step */
};

static void gen_demo_iq(struct spec_capture *cap, uint32_t band, uint64_t lo_hz, double fs_hz,
			uint32_t n_words, uint32_t *out_words)
{
	static const struct demo_sig sigs_2g[] = {
		{ 2412.0, 18.0, 260.0f, 3, 0 },   /* Wi-Fi Ch 1 */
		{ 2437.0, 18.0, 420.0f, 0, 0 },   /* Wi-Fi Ch 6 (active AP) */
		{ 2462.0, 18.0, 190.0f, 4, 1 },   /* Wi-Fi Ch 11 */
		{ 2426.0,  2.0, 310.0f, 2, 0 },   /* BLE Adv Ch 38 */
		{ 2480.0,  2.0, 280.0f, 3, 2 },   /* BLE Adv Ch 39 */
	};
	static const struct demo_sig sigs_5g[] = {
		{ 5180.0, 20.0, 310.0f, 0, 0 },   /* Ch 36 */
		{ 5210.0, 76.0, 240.0f, 2, 1 },   /* Ch 42 80 MHz */
		{ 5500.0, 38.0, 180.0f, 3, 0 },   /* Ch 100 DFS */
		{ 5745.0, 20.0, 380.0f, 0, 0 },   /* Ch 149 */
		{ 5775.0, 76.0, 340.0f, 2, 0 },   /* Ch 155 80 MHz */
	};
	static const struct demo_sig sigs_6g[] = {
		{ 5975.0, 76.0, 230.0f, 2, 0 },   /* 6 GHz PSC Ch 5 */
		{ 6185.0, 154.0, 320.0f, 0, 0 },  /* 6 GHz 160 MHz */
		{ 6505.0, 76.0, 200.0f, 3, 1 },   /* 6 GHz mid */
		{ 6875.0, 38.0, 170.0f, 4, 2 },   /* 6 GHz upper */
	};
	const struct demo_sig *sigs = (band == 0) ? sigs_2g : (band == 1 ? sigs_5g : sigs_6g);
	size_t nsigs = (band == 0) ? (sizeof(sigs_2g) / sizeof(sigs_2g[0]))
		     : (band == 1 ? (sizeof(sigs_5g) / sizeof(sigs_5g[0]))
				  : (sizeof(sigs_6g) / sizeof(sigs_6g[0])));

	double lo_mhz = (double)lo_hz * 1e-6;
	double fs_mhz = fs_hz * 1e-6;
	float gain_scale = cap->cur_gain.agc ? 1.0f : powf(10.0f, ((float)(cap->cur_gain.lna - 4) * 5.8f +
								   (float)(cap->cur_gain.lpf - 9) * 1.8f) / 20.0f);
	float noise_sigma = 14.0f * gain_scale;
	uint64_t tick = cap->demo_tick++;
	double hop_mhz = 2404.0 + (double)((tick * 13u) % 74u);

	/* Precompute active tone phasors once per step (complex rotation avoids cos/sin per sample). */
	struct demo_tone tones[64];
	size_t ntones = 0;

	for (size_t s = 0; s < nsigs; s++) {
		if (sigs[s].duty_mod && ((int)(tick % (uint64_t)sigs[s].duty_mod) != sigs[s].duty_phase))
			continue;
		double off = sigs[s].center_mhz - lo_mhz;

		if (fabs(off) > 0.48 * fs_mhz)
			continue;
		float a = sigs[s].amp * gain_scale * 0.34f;

		for (int c = -4; c <= 4 && ntones < 63; c++) {
			double fc = off + ((double)c / 9.0) * sigs[s].bw_mhz;
			double w = 2.0 * M_PI * (fc / fs_mhz);
			double p0 = (double)((s * 7u + (size_t)(c + 5) * 19u + tick) & 255u) * 0.02454;

			tones[ntones].pr = a * (float)cos(p0);
			tones[ntones].pi = a * (float)sin(p0);
			tones[ntones].dr = (float)cos(w);
			tones[ntones].di = (float)sin(w);
			ntones++;
		}
	}
	if (band == 0 && fabs(hop_mhz - lo_mhz) < 0.48 * fs_mhz && ntones < 64) {
		double w = 2.0 * M_PI * ((hop_mhz - lo_mhz) / fs_mhz);
		float a = 480.0f * gain_scale;

		tones[ntones].pr = a;
		tones[ntones].pi = 0.0f;
		tones[ntones].dr = (float)cos(w);
		tones[ntones].di = (float)sin(w);
		ntones++;
	}

	for (uint32_t n = 0; n < n_words; n++) {
		float re = rand_gauss(&cap->rng_state) * noise_sigma;
		float im = rand_gauss(&cap->rng_state) * noise_sigma;

		for (size_t t = 0; t < ntones; t++) {
			float pr = tones[t].pr, pi = tones[t].pi;

			re += pr;
			im += pi;
			tones[t].pr = pr * tones[t].dr - pi * tones[t].di;
			tones[t].pi = pr * tones[t].di + pi * tones[t].dr;
		}
		int ii = (int)lrintf(re);
		int qq = (int)lrintf(im);

		if (ii > MT7996_IQ_MAX) ii = MT7996_IQ_MAX;
		else if (ii < MT7996_IQ_MIN) ii = MT7996_IQ_MIN;
		if (qq > MT7996_IQ_MAX) qq = MT7996_IQ_MAX;
		else if (qq < MT7996_IQ_MIN) qq = MT7996_IQ_MIN;
		out_words[n] = MT7996_IQ_WORD(ii, qq);
	}
}

/* Capture up to SPEC_WIN_SAMPLES (2048) contiguous path-0 samples from one ICAP0 trigger:
 *   samples 0..1023    -> 0x00464000..0x00464ffc (beats 0..511 low half)
 *   samples 1024..2047 -> 0x00466000..0x00466ffc (beats 512..1023 low half). */
static int capture_one_window(struct spec_capture *cap, uint32_t n_words, uint32_t *out_words,
			      char *err, size_t err_cap)
{
	const uint32_t poll_op = MT7996_PROBE_CTL_OP_POLL | (2000u << 12); /* 2000 us timeout */
	const uint32_t ops[16][4] = {
		{ MT7996_PROBE_CTL_OP_W32, MT7996_ICAP_CR0(0),          MT7996_ICAP_CR0_HELD,          0 },
		{ MT7996_PROBE_CTL_OP_W32, MT7996_ICAP_CR0(0),          MT7996_ICAP_CR0_IDLE,          0 },
		{ MT7996_PROBE_CTL_OP_W32, MT7996_CAP_ROUTE_GRANT_B,    MT7996_CAP_ROUTE_GRANT_B_ALL,  0 },
		{ MT7996_PROBE_CTL_OP_W32, MT7996_CAP_ROUTE_OWNER,      0u,                            0 },
		{ MT7996_PROBE_CTL_OP_W32, MT7996_CAP_ROUTE_WINDOW,     MT7996_CAP_ROUTE_WINDOW_UPPER, 0 },
		{ MT7996_PROBE_CTL_OP_W32, MT7996_CAP_ROUTE_WPATH,      MT7996_CAP_ROUTE_WPATH_ICAP0,  0 },
		{ MT7996_PROBE_CTL_OP_W32, MT7996_CAP_ROUTE_WPATH2,     0u,                            0 },
		{ MT7996_PROBE_CTL_OP_W32, MT7996_ICAP_CR2(0),          MT7996_ICAP_WINDOW_START,      0 },
		{ MT7996_PROBE_CTL_OP_W32, MT7996_ICAP_CR3(0),          MT7996_ICAP_WINDOW_END,        0 },
		{ MT7996_PROBE_CTL_OP_W32, MT7996_ICAP_CR5(0),          1024u,                         0 },
		{ MT7996_PROBE_CTL_OP_W32, MT7996_ICAP_CR10(0),         0u,                            0 },
		{ MT7996_PROBE_CTL_OP_W32, MT7996_ICAP_CR0(0),          MT7996_ICAP_CR0_ARM,           0 },
		{ MT7996_PROBE_CTL_OP_W32, MT7996_ICAP_CR0(0),          MT7996_ICAP_CR0_TRIGGER,       0 },
		{ poll_op,                 MT7996_ICAP_CR0(0),          MT7996_ICAP_CR0_CAPTURE,       0 },
		{ MT7996_PROBE_CTL_OP_W32, MT7996_ICAP_CR0(0),          MT7996_ICAP_CR0_IDLE,          0 },
		{ MT7996_PROBE_CTL_OP_W32, MT7996_CAP_ROUTE_GRANT_B,    0u,                            0 },
	};
	const uint32_t cleanup = (2u << 16) | 14u;

	if (ctl_exec(cap->io, cap->poll_us, ops, 16, cleanup, NULL, 0, err, err_cap) < 0)
		return -1;

	/* Fast SYSRAM window readback:
	 *  - OP_R32 only uses op[0] (opcode) and op[1] (address).
	 *  - Using chunk=127 packs 127 op[1] address writes + 1 REQ write into exactly
	 *    2 CTL ioctls (64 + 64), piggybacking the first REQ/ACK poll onto the 2nd ioctl.
	 *  - Results (CTL_RES, inside 0x00900000..0x0090ffff) are read in 1 W1700K_SDR_READ_MEM
	 *    ioctl when available -> 3 ioctls per 127 words (down from 13 originally). */
	uint32_t st[4];

	if (ctl_rd(cap->io, MT7996_PROBE_CTL_REQ, st, 2)) {
		snprintf(err, err_cap, "win_rd: read mailbox state failed");
		return -1;
	}
	if (st[0] != st[1]) {
		snprintf(err, err_cap, "win_rd: mailbox busy (%u != %u)", st[0], st[1]);
		return -1;
	}
	uint32_t req = st[0];
	uint32_t prev_chunk = 0;
	const uint32_t max_chunk = MT7996_PROBE_CTL_MAX - 1u; /* 127: 127 addrs + 1 REQ = 128 = 2 ioctls */
	uint32_t waddr[2 * MT7996_PROBE_CTL_MAX + 4u];
	uint32_t wval[2 * MT7996_PROBE_CTL_MAX + 4u];

	for (uint32_t off = 0; off < n_words; off += max_chunk) {
		uint32_t chunk = (n_words - off < max_chunk) ? (n_words - off) : max_chunk;
		unsigned int nw = 0;

		if (off == 0u) {
			for (uint32_t k = 0; k < chunk; k++) {
				uint32_t idx = off + k;
				uint32_t page_ofs = (idx & 1024u) ? 0x2000u : 0u;

				waddr[nw] = MT7996_PROBE_CTL_OP(k);
				wval[nw++] = MT7996_PROBE_CTL_OP_R32;
				waddr[nw] = MT7996_PROBE_CTL_OP(k) + 4u;
				wval[nw++] = MT7996_IQ_WIN_BASE + page_ofs + 4u * (idx & 1023u);
			}
		} else {
			for (uint32_t k = 0; k < chunk; k++) {
				uint32_t idx = off + k;
				uint32_t page_ofs = (idx & 1024u) ? 0x2000u : 0u;

				waddr[nw] = MT7996_PROBE_CTL_OP(k) + 4u;
				wval[nw++] = MT7996_IQ_WIN_BASE + page_ofs + 4u * (idx & 1023u);
			}
		}
		if (chunk != prev_chunk) {
			waddr[nw] = MT7996_PROBE_CTL_COUNT;
			wval[nw++] = chunk;
			if (prev_chunk == 0u) {
				waddr[nw] = MT7996_PROBE_CTL_CLEANUP;
				wval[nw++] = 0u;
			}
			prev_chunk = chunk;
		}
		req = (req + 1u) ? (req + 1u) : 1u;
		waddr[nw] = MT7996_PROBE_CTL_REQ;
		wval[nw++] = req;

		/* Write all batches; piggyback initial REQ/ACK status read on the final write ioctl. */
		unsigned int at = 0;

		while (at + CTL_IOCTL_WORDS < nw) {
			if (cap->io->ctl(cap->io->ctx, waddr + at, wval + at, (int)CTL_IOCTL_WORDS, 0, NULL, 0)) {
				snprintf(err, err_cap, "win_rd: write ops failed");
				return -1;
			}
			at += CTL_IOCTL_WORDS;
		}
		if (cap->io->ctl(cap->io->ctx, waddr + at, wval + at, (int)(nw - at),
				 MT7996_PROBE_CTL_REQ, st, 4)) {
			snprintf(err, err_cap, "win_rd: post req failed");
			return -1;
		}

		uint64_t deadline = cap_mono_us() + 500000ull;

		for (;;) {
			if (st[1] == req) {
				if (st[2]) {
					snprintf(err, err_cap, "win_rd: op %u failed (code %u)",
						 st[2] >> 8, st[2] & 0xffu);
					return -1;
				}
				break;
			}
			if (cap_mono_us() >= deadline) {
				snprintf(err, err_cap, "win_rd: timeout waiting for ack %u", req);
				return -1;
			}
			if (cap->poll_us > 0u)
				usleep(cap->poll_us);
			else
				sched_yield();
			if (ctl_rd(cap->io, MT7996_PROBE_CTL_REQ, st, 4)) {
				snprintf(err, err_cap, "win_rd: poll mailbox failed");
				return -1;
			}
		}
		if (cap->mem_read) {
			if (cap->mem_read(cap->mem_ctx, MT7996_PROBE_CTL_RES(0), out_words + off, chunk)) {
				snprintf(err, err_cap, "win_rd: mem_read results failed");
				return -1;
			}
		} else if (ctl_rd(cap->io, MT7996_PROBE_CTL_RES(0), out_words + off, chunk)) {
			snprintf(err, err_cap, "win_rd: read results failed");
			return -1;
		}
	}
	return 0;
}

int spec_capture_step(struct spec_capture *cap, uint32_t band, uint64_t lo_hz, double fs_hz,
		      uint32_t n_words, uint32_t *out_words, char *err, size_t err_cap)
{
	if (!out_words || !n_words || n_words > SPEC_MAX_SAMPLES || band >= SPEC_NUM_BANDS) {
		snprintf(err, err_cap, "bad capture args (band=%u n=%u)", band, n_words);
		return -1;
	}
	if (cap->demo || !cap->io) {
		gen_demo_iq(cap, band, lo_hz, fs_hz, n_words, out_words);
		return 0;
	}

	/* 1. Select band if changed (sets ICAPCR8 for all 3 ICAP engines via firmware RF op). */
	if (cap->cur_band != band) {
		struct radio_err re = { "" };

		if (radio_rf(cap->io, MT7996_PROBE_CTL_RF_BAND, band, 0, 0, NULL, &re) < 0) {
			snprintf(err, err_cap, "rf band %u: %s", band, re.text);
			return -1;
		}
		cap->cur_band = band;
	}

	/* 2. Retune LO only when this band's LO actually changes (0 retunes for single-step 2.4 GHz). */
	if (cap->cur_lo[band] != lo_hz) {
		struct radio_err re = { "" };
		int rc = radio_rf(cap->io, MT7996_PROBE_CTL_RF_TUNE, band,
				  (uint32_t)lo_hz, (uint32_t)(lo_hz >> 32), NULL, &re);

		if (rc < 0) {
			snprintf(err, err_cap, "rf tune band %u %.1f MHz: %s", band, (double)lo_hz * 1e-6, re.text);
			return -1;
		}
		cap->cur_lo[band] = lo_hz;
		cap->retunes++;
		if (cap->settle_us > 0u)
			usleep(cap->settle_us);
	}

	/* 3. One or more back-to-back SYSRAM window captures (2048 path-0 samples each). */
	for (uint32_t done = 0; done < n_words; done += SPEC_WIN_SAMPLES) {
		uint32_t take = (n_words - done < SPEC_WIN_SAMPLES) ? (n_words - done) : SPEC_WIN_SAMPLES;

		if (capture_one_window(cap, take, out_words + done, err, err_cap) < 0)
			return -1;
	}
	return 0;
}
