/* SPDX-License-Identifier: MIT */
/* The sniffer's pipeline: the stream ring in, capture blocks out. See sniff.c. */
#ifndef SNIFFER_SNIFF_H
#define SNIFFER_SNIFF_H

#include "capture.h"
#include "front.h"

#define SNIFF_FRAMES_MGMT 0	/* management frames (beacons, probe responses and the rest): a survey */
#define SNIFF_FRAMES_ALL 1	/* every frame, and a record of every PPDU that could not be read */

struct sniff_cfg {
	double fs, lo_hz;		/* the capture */
	uint16_t channels;		/* bit n: channel n */
	int workers;
	int format;			/* CAP_PCAPNG or CAP_PCAP */
	int header;			/* CAP_HEADER_RADIOTAP or CAP_HEADER_PPI */
	int frames;			/* SNIFF_FRAMES_MGMT or SNIFF_FRAMES_ALL */
	int bad_fcs;			/* deliver frames whose FCS fails (marked so) */
	int phy_records;		/* SNIFF_FRAMES_ALL, radiotap: deliver PPDUs that were recognised and not
					 * demodulated */
	/* A frame's level in dBm (capture.h). From a measured figure: what the converter's full
	 * scale is in dBm at the gain the stream began with. Failing that, from an assumed one:
	 * what the noise of the receiver's front end in a channel is taken to be, the frame's level
	 * being that plus its ratio to that noise, which is measured (sniff_gain). */
	int have_cal;
	float cal_db;
	int have_noise;
	float noise_dbm;
	float open_db, strong_db;	/* the detector's thresholds above the noise */
	double shed_s, drop_s;		/* how far behind: only management frames not just heard; nothing */
	double beacon_dedup_s;		/* mgmt mode: skip repeat beacons from same BSSID within this window (0: off) */
	int verbose;			/* every burst and PPDU on stderr */
};

struct sniff_stats {
	uint64_t slices, slices_lost;	/* followed; written over before they were looked at */
	uint64_t bursts, bursts_shed, bursts_dropped;
	uint64_t images;		/* bursts that were mirror images of another channel's (detect.c) */
	uint64_t second_tries;		/* bursts received again on the next channel, the first having given nothing */
	uint64_t duplicates;		/* PPDUs found a second time (through another burst) and not reported again */
	uint64_t ppdus, headers_only, frames, bad_fcs;
	uint64_t unwanted;		/* PPDUs passed over, and frames read and not delivered, because only
					 * management frames were asked for */
	uint64_t repeats;		/* management frames passed over while behind: the same transmitter had
					 * just sent one of the kind (they are among headers_only and dropped) */
	uint64_t dropped;		/* PPDUs and bursts not delivered because the receiver was behind */
	uint64_t converted;		/* samples of the capture the down-converters read: all of a burst's
					 * when its frames are read whole, a part when they are passed over */
	uint64_t located;		/* records delivered with where they were received */
	uint64_t clock_sets;		/* times the stream's clock was set by the GPS receiver */
	int queued;
	float floor_dbfs[CHANNELS_MAX];
};

struct sniff;
typedef void (*sniff_emit_fn)(void *ctx, const uint8_t *block, size_t len);

struct sniff *sniff_new(const struct sniff_cfg *cfg, const struct ring_view *view, sniff_emit_fn emit, void *ctx);
void sniff_free(struct sniff *s);
/* Follow the ring from completion `from_seq`, which was on the air at `epoch_ns` (since 1970).
 * -1: a thread could not be made, and then none of them runs. */
int sniff_start(struct sniff *s, uint64_t from_seq, uint64_t epoch_ns);
/* Stop at once: the stream has ended and what is queued is dropped. Nothing, if it is not
 * running. */
void sniff_stop(struct sniff *s);
/* Stop once everything up to completion `upto_seq` has been through (a recording played back). */
void sniff_drain(struct sniff *s, uint64_t upto_seq);
void sniff_stats(struct sniff *s, struct sniff_stats *out);
/* The largest sample magnitude the detector has read since this was last asked. */
int sniff_take_peak(struct sniff *s);
int sniff_take_clips(struct sniff *s);
/* Dynamically update the software detector's active channel bitmask (for hybrid HW-MAC offload). */
void sniff_set_channels(struct sniff *s, uint16_t channels);

/* Where the unit is, and what time it is: a fix of its GPS receiver (gps.h), which came when
 * the capture was at sample `at`. Every frame on the air from then on is where the fix says,
 * until the next one comes or for SNIFF_FIX_KEEPS_S; a frame gets the last fix that had come
 * when it was on the air, however much later it is decoded. And if the fix has its time, the
 * stream's clock is kept to it (struct gps_clock): 1 when this fix set it. */
#define SNIFF_FIX_KEEPS_S 2.5
int sniff_fix(struct sniff *s, int64_t at, const struct gps_fix *fix);
/* The capture's newest sample, and the stream's time of a sample (nanoseconds since 1970). */
int64_t sniff_newest(struct sniff *s);
/* The receiver's gain is changed: from sample `at` on (to be called before it is, so that
 * nothing received with the new gain lies before `at`) it is `less_db` under what the stream
 * began with; SNIFF_GAIN_UNKNOWN: by an amount nobody measured. Levels follow it. The noise in a
 * channel is the front end's, which goes down with the gain, and what comes behind it, which
 * does not: with the gain down, a frame's ratio to that noise says too little of its level. So
 * each channel's noise at the full gain is remembered when the gain leaves it, and the front
 * end's part at a lower gain is that, less_db down (or all of the noise, where that is less). */
#define SNIFF_GAIN_UNKNOWN (-1.0f)
#define SNIFF_GAINS 16		/* changes that may lie ahead of where the stream is being read */
void sniff_gain(struct sniff *s, int64_t at, float less_db);
uint64_t sniff_time_ns(struct sniff *s, int64_t sample);

#endif
