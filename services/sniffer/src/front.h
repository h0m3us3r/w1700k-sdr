/* SPDX-License-Identifier: MIT */
/* The wideband front of the sniffer: the radio's stream ring as a reader sees it, the burst
 * detector that says where in it something as wide as a Wi-Fi channel was on the air, and the
 * down-converter that turns one such stretch of one channel into a 20 Msps channel stream
 * (wifi.h). Compute follows what is on the air, not the bandwidth captured: the detector reads
 * a thirty-second of the samples, and the down-converter only those of a burst.
 *
 * A sample's place is counted from the ring's completion 0: sample = completion * 2048 + index.
 */
#ifndef SNIFFER_FRONT_H
#define SNIFFER_FRONT_H

#include <stdint.h>

#include "wifi.h"

#define SLICE_SAMPLES 2048
#define SLICE_BYTES 8192
#define CHANNELS_MAX 15			/* 1..14 */

/* The stream ring (struct w1700k_sdr_stream_ring and the slices behind it), or a recording laid
 * out the same way. */
struct ring_view {
	const uint64_t *completed;	/* completions so far; read with ring_completed() */
	const uint32_t *ctrl;		/* per slice: the descriptor's word, its length in [29:16] */
	const uint8_t *slices;
	uint32_t n_slices, slots;
	int final;			/* nothing more will be completed: a recording */
};

static inline uint64_t ring_completed(const struct ring_view *v)
{
	return __atomic_load_n(v->completed, __ATOMIC_ACQUIRE);
}

/* Completion `seq` as 2048 sample words, or NULL: not there yet, overwritten since, about to be,
 * or not a raw slice of samples. */
static inline const uint32_t *ring_slice(const struct ring_view *v, uint64_t seq)
{
	uint64_t done = ring_completed(v);

	if (seq >= done || done - seq > v->n_slices - v->slots - 64)
		return NULL;
	if (((v->ctrl[seq % v->n_slices] >> 16) & 0x3fffu) != SLICE_BYTES)
		return NULL;
	return (const uint32_t *)(const void *)(v->slices + (seq % v->n_slices) * (uint64_t)SLICE_BYTES);
}

static inline double wifi_channel_hz(int channel)
{
	return channel == 14 ? 2484e6 : 2407e6 + 5e6 * channel;
}

/* ---- the burst detector (detect.c) ------------------------------------------------------------ */

struct burst {
	int channel;
	int alt;		/* the next nearest channel, where the power's centre lay between two (else 0) */
	int64_t first, last;	/* samples: from a slice before the first seen to a slice after the last */
	float power, floor;	/* the channel's mean power in the burst and its noise, per sample, in
				 * the capture's units (|x|^2 with x in converter steps) */
	float alt_floor;	/* noise floor of `alt`, if alt != 0 */
};

struct detect_cfg {
	double fs, lo_hz;		/* the capture: samples a second, and the LO */
	uint16_t channels;		/* bit n: channel n is listened for */
	float open_db, strong_db;	/* above the noise: over two slices running, or in one */
};

struct detect;
typedef void (*burst_fn)(void *ctx, const struct burst *b);

struct detect *detect_new(const struct detect_cfg *cfg, burst_fn fn, void *ctx);
void detect_free(struct detect *d);
/* The next completion: its samples, or NULL where it holds none (bursts are closed there). */
void detect_slice(struct detect *d, uint64_t seq, const uint32_t *words);
/* Forget open bursts without emitting them (used when stopping a stream). */
void detect_reset(struct detect *d);
/* Update the active channel bitmask dynamically (e.g. to mask out channels handled by hardware MAC). */
void detect_set_channels(struct detect *d, uint16_t channels);
/* Bursts so far that were another channel's mirror image, and were not handed on. */
uint64_t detect_images(const struct detect *d);
/* The capture's own offset as the detector has it by now (the converter's zero is not 0 V). */
void detect_dc(const struct detect *d, float *i, float *q);
/* The largest |I| or |Q| among the samples it has read since this was last asked (8191 is the
 * converter's limit), from any thread. */
int detect_take_peak(struct detect *d);
int detect_take_clips(struct detect *d);
/* The noise the detector takes channel `ch` to have, per sample. */
float detect_floor(const struct detect *d, int ch);

/* ---- the down-converter (ddc.c) --------------------------------------------------------------- */

struct ddc;

/* A channel stream of `channel` from the capture's sample `first` to `last`. NULL without memory
 * or when the capture's rate is not 40, 80 or 160 Msps.
 *
 * `last` is as far as a reader can go, which is further than the burst: a frame says how long
 * it is, and is read to its end whatever the detector made of its last symbols. Samples the
 * radio has not written yet are waited for, a slice's time at a time. */
struct ddc *ddc_new(const struct ring_view *v, double fs, double lo_hz);
void ddc_free(struct ddc *d);
void ddc_start(struct ddc *d, int channel, int64_t first, int64_t last, float dc_i, float dc_q);
/* The stream's first sample at or after the capture's sample `input`. */
int64_t ddc_stream_of(const struct ddc *d, int64_t input);
/* As struct cstream's fill and skip. */
int ddc_fill(void *ctx, cf *dst, int max);
void ddc_skip(void *ctx, int64_t count);
/* The capture's sample that the stream's sample `n` is. */
int64_t ddc_input_of(const struct ddc *d, int64_t n);
/* 1 when the stream ended because the ring had overwritten the samples. */
int ddc_lapped(const struct ddc *d);
/* The capture's samples read and converted since ddc_start: what a stream cost. Those passed
 * over (ddc_skip) are not among them. */
int64_t ddc_converted(const struct ddc *d);

#endif
