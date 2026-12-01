/* SPDX-License-Identifier: MIT */
/* nRF24 / Enhanced ShockBurst / XN297 2.4 GHz wideband passive sniffer:
 * shared types, RF constants, bounded string builder, and module interfaces. */
#ifndef ESB_H
#define ESB_H

#include <complex.h>
#include <stddef.h>
#include <stdint.h>

#include "gps.h"

typedef float _Complex cf;

/* Stream ring geometry (matches w1700k_sdr driver and sniffer/src/front.h). */
#define ESB_SLICE_SAMPLES 2048
#define ESB_SLICE_BYTES 8192

/* nRF24 2.4 GHz grid: 126 channels at 2400..2525 MHz, 1 MHz spacing (nRF24L01+ PS §6.3). */
#define ESB_NCHAN 126
#define ESB_CH0_HZ 2400000000.0
#define ESB_CH_SPACING_HZ 1000000.0
#define ESB_DEFAULT_FS 160000000.0
#define ESB_DEFAULT_LO_HZ 2462500000.0
#define ESB_DEFAULT_PCAP_PORT 57014
#define ESB_DEFAULT_HTTP_PORT 57015

/* DDC output sample rate: exact 8.0 Msps at 160, 80, and 40 Msps capture rates
 * -> exact integer samples/symbol: 4 (2 Mbps), 8 (1 Mbps), 32 (250 kbps). */
#define ESB_CHAN_FS_HZ 8000000.0

/* Packet limits (nRF24L01+ PS §7.3). */
#define ESB_ADDR_MIN 3
#define ESB_ADDR_MAX 5
#define ESB_PAYLOAD_MAX 32
#define ESB_CRC_MAX 2
#define ESB_BODY_BITS_MAX (ESB_ADDR_MAX * 8 + 9 + ESB_PAYLOAD_MAX * 8 + ESB_CRC_MAX * 8)

/* Rate bitmask flags. */
#define ESB_RATE_MASK_2M   (1u << 0)
#define ESB_RATE_MASK_1M   (1u << 1)
#define ESB_RATE_MASK_250K (1u << 2)
#define ESB_RATE_MASK_ALL  (ESB_RATE_MASK_2M | ESB_RATE_MASK_1M | ESB_RATE_MASK_250K)

/* Gain tracking sentinel (matches SNIFF_GAIN_UNKNOWN / ELRS_GAIN_UNKNOWN). */
#define ESB_GAIN_UNKNOWN (-1.0f)
#define ESB_GAINS 16
#define ESB_FIX_KEEPS_S 2.5

static inline double esb_channel_hz(int ch)
{
	return ESB_CH0_HZ + ESB_CH_SPACING_HZ * (double)ch;
}

/* ---- stream ring view ------------------------------------------------------------------------- */

struct esb_ring_view {
	const uint64_t *completed;
	const uint32_t *ctrl;
	const uint8_t *slices;
	uint32_t n_slices, slots;
	int final;
};

static inline uint64_t esb_ring_completed(const struct esb_ring_view *v)
{
	return __atomic_load_n(v->completed, __ATOMIC_ACQUIRE);
}

static inline const uint32_t *esb_ring_slice(const struct esb_ring_view *v, uint64_t seq)
{
	uint64_t done = esb_ring_completed(v);
	uint64_t keep = v->n_slices > v->slots + 64 ? (uint64_t)(v->n_slices - v->slots - 64) : 0;

	if (seq >= done || done - seq > keep)
		return NULL;
	if (((v->ctrl[seq % v->n_slices] >> 16) & 0x3fffu) != ESB_SLICE_BYTES)
		return NULL;
	return (const uint32_t *)(const void *)(v->slices + (seq % v->n_slices) * (uint64_t)ESB_SLICE_BYTES);
}

/* ---- overflow-safe bounded string builder (esb_proto.c) --------------------------------------- */

struct esb_sb {
	char *buf;
	size_t cap;
	size_t len;
	int truncated;
};

void esb_sb_init(struct esb_sb *sb, char *buf, size_t cap);
void esb_sb_puts(struct esb_sb *sb, const char *s);
void esb_sb_printf(struct esb_sb *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void esb_sb_put_json_str(struct esb_sb *sb, const char *s);

/* ---- framing, CRC & XN297 (esb_proto.c) ------------------------------------------------------- */

#define XN297_SCRAMBLE_LEN 42
extern const uint8_t xn297_scramble[XN297_SCRAMBLE_LEN];

uint16_t esb_crc(const uint8_t *bits, int nbits, uint16_t poly, uint16_t init, int width);
uint8_t esb_crc8(const uint8_t *bits, int nbits);
uint16_t esb_crc16(const uint8_t *bits, int nbits);
uint8_t esb_bitrev8(uint8_t b);

enum esb_kind {
	ESB_ENHANCED = 0,
	ESB_LEGACY = 1,
	ESB_XN297 = 2,
	ESB_XN297_ENHANCED = 3,
	ESB_EXT9 = 4			/* 9-bit extended header (MSB=1 + seq8) + 31B payload = 257b + CRC16 */
};

struct esb_packet {
	uint8_t addr[ESB_ADDR_MAX];
	int addr_len;
	uint8_t payload[ESB_PAYLOAD_MAX];
	int payload_len;
	int pid, no_ack;
	int crc_len;			/* 1 or 2 */
	uint16_t crc;			/* validated CRC value */
	enum esb_kind kind;
	int bit_offset;			/* bit offset in demodulated burst where address began */
	int ambig_leg32;		/* 1 if single-packet ESB_EXT9 also passed 256b Legacy CRC-16 */
};

struct esb_scan_cfg {
	int try_enhanced;		/* ESB with 9-bit PCF (default 1) */
	int try_legacy;			/* Legacy ShockBurst without PCF (default 0) */
	int try_xn297;			/* Real XN297 (0x71 0x0F 0x55 preamble, standard + enhanced) */
	uint16_t xn297_crc_init;	/* default 0xB5D2 */
	uint16_t xn297_crc_xorout;	/* extra final XOR mask for vendor clones (default 0x0000) */
	int crc8;			/* also try 1-byte CRC (default 0) */
	int require_preamble;		/* verify 0xAA/0x55 preamble before ESB address (default 1) */
	int addr_min, addr_max;		/* 3..5 */
};

void esb_scan_cfg_default(struct esb_scan_cfg *cfg);

typedef void (*esb_found_fn)(void *ctx, const struct esb_packet *p);

int esb_scan(const uint8_t *bits, int nbits, const struct esb_scan_cfg *cfg, esb_found_fn cb, void *ctx);

/* ---- wideband 126-channel burst detector (esb_detect.c) --------------------------------------- */

struct esb_burst {
	int channel;			/* 0..125 */
	int64_t first, last;		/* capture sample indices */
	float power, floor;		/* linear power & channel floor in ADC^2 units */
};

struct esb_detect_cfg {
	double fs, lo_hz;
	float open_db, strong_db;
	double max_us;			/* default 1600 us (covers full 32B 250 kbps packet = 1316 us) */
	uint8_t chan_mask[16];		/* 126-bit mask of enabled channels (all 0 = all 0..125) */
};

struct esb_detect;
typedef void (*esb_burst_fn)(void *ctx, const struct esb_burst *b);

struct esb_detect *esb_detect_new(const struct esb_detect_cfg *cfg, esb_burst_fn cb, void *ctx);
void esb_detect_free(struct esb_detect *d);
int esb_detect_stride(const struct esb_detect *d);
void esb_detect_slice(struct esb_detect *d, uint64_t seq, const uint32_t *words);
void esb_detect_reset(struct esb_detect *d);
void esb_detect_dc(const struct esb_detect *d, float *i, float *q);
int esb_detect_take_peak(struct esb_detect *d);
int esb_detect_take_clips(struct esb_detect *d);
float esb_detect_floor(const struct esb_detect *d, int ch);
uint64_t esb_detect_images(const struct esb_detect *d);

/* ---- on-demand cascaded half-band DDC (esb_ddc.c) --------------------------------------------- */

struct esb_ddc;

struct esb_ddc *esb_ddc_new(const struct esb_ring_view *v, double fs, double lo_hz);
void esb_ddc_free(struct esb_ddc *d);
/* Extract channel [first, last] into `out` at exact 8.0 Msps.
 * Returns number of output samples written (<= max_out). */
int esb_ddc_extract(struct esb_ddc *d, int channel, int64_t first, int64_t last, float dc_i, float dc_q,
		    cf *out, int max_out, int64_t *out_start_sample);
/* Extract two overlapping channels at 160 Msps in a single shared pass over the capture ring.
 * Falls back to two sequential extractions when capture rate != 160 Msps. */
void esb_ddc_extract2(struct esb_ddc *d,
		      int ch0, int64_t first0, int64_t last0, cf *out0, int max_out0,
		      int64_t *out_start0, int *n_out0,
		      int ch1, int64_t first1, int64_t last1, cf *out1, int max_out1,
		      int64_t *out_start1, int *n_out1,
		      float dc_i, float dc_q);
int esb_ddc_lapped(const struct esb_ddc *d);
int64_t esb_ddc_converted(const struct esb_ddc *d);

/* ---- GFSK demodulator (esb_demod.c) ----------------------------------------------------------- */

/* Demodulate `nsamp` complex baseband samples at `sps` samples/symbol into hard bits.
 * Estimates CFO strictly over the active burst envelope (ignoring leading/trailing noise),
 * returning mean frequency in rad/sample via `mean_freq` and active-burst mean power via `mean_pwr`.
 * For multi-rate scanning of one burst, call `esb_demod_prep` once and `esb_demod_slice` per rate. */
int esb_demod_prep(const cf *iq, int nsamp, float *freq_scratch, float *pwr_scratch,
		   double *mean_freq, float *mean_pwr, float *p_thr_out,
		   int *act_first_out, int *act_last_out);
int esb_demod_slice(const float *freq, const float *pwr, int nf, int act_first, int act_last,
		    int sps, double mean_freq, float p_thr, uint8_t *bits, int max_bits, int *start_sample_out);
int esb_demod_into(const cf *iq, int nsamp, int sps, float *freq_scratch, float *pwr_scratch,
		   uint8_t *bits, int max_bits, double *mean_freq, float *mean_pwr);

/* ---- thread-safe per-device tracker (esb_track.c) --------------------------------------------- */

#define ESB_TRACK_MAX 512

struct esb_track_cfg {
	int confirm_crc16;		/* hits before enhanced CRC-16 device confirmed (default 2) */
	int confirm_other;		/* hits before CRC-8 / legacy / XN297 confirmed (default 3) */
	double expire_ms;		/* forget silent devices after this ms (default 30000) */
	int keep_payload;		/* retain last payload (default 1) */
};

struct esb_rx_meta {
	uint64_t t_ns;
	int channel;
	int rate_bps;
	float rssi_dbfs;
	float noise_dbfs;
	float rssi_dbm;
	float noise_dbm;
	int have_dbm;
	float cfo_hz;
	int has_fix;
	struct gps_fix fix;
};

struct esb_tracker;

void esb_track_cfg_default(struct esb_track_cfg *cfg);
struct esb_tracker *esb_track_new(const struct esb_track_cfg *cfg);
void esb_track_free(struct esb_tracker *t);
void esb_track_set_keep_payload(struct esb_tracker *t, int keep);
void esb_track_clear(struct esb_tracker *t);
/* Fold in one validated packet. Returns 1 if device just became confirmed, 2 if already confirmed, 0 if unconfirmed. */
int esb_track_add(struct esb_tracker *t, const struct esb_packet *p, const struct esb_rx_meta *m);
int esb_track_prefers_legacy(struct esb_tracker *t, const uint8_t *addr, int addr_len, int rate_bps);
void esb_track_expire(struct esb_tracker *t, uint64_t now_ns);
void esb_track_counts(struct esb_tracker *t, int *total_devs, int *confirmed_devs);
int esb_track_json(struct esb_tracker *t, char *buf, size_t cap, uint64_t now_ns);
/* Format a single validated packet/device SSE event JSON into buf; returns length written. */
int esb_packet_json(const struct esb_packet *p, const struct esb_rx_meta *m, int confirmed,
		    int include_payload, char *buf, size_t cap);

/* ---- classic PCAP DLT_USER0 writer (esb_capture.c) -------------------------------------------- */

#define ESB_DLT_USER0 147
#define ESB_PCAP_MAGIC 0xa1b2c3d4u
#define ESB_PCAP_VERSION 1
#define ESB_PCAP_HDR_LEN 18
#define ESB_CAP_PREAMBLE_LEN 24
#define ESB_CAP_RECORD_MAX (16 + ESB_PCAP_HDR_LEN + ESB_PAYLOAD_MAX)

enum esb_rate_code { ESB_RATE_250K = 0, ESB_RATE_1M = 1, ESB_RATE_2M = 2 };

size_t esb_cap_preamble(uint8_t *out);
size_t esb_cap_record(uint8_t *out, const struct esb_packet *p, const struct esb_rx_meta *m, int include_payload);

/* ---- pipeline (esb_pipe.c) -------------------------------------------------------------------- */

struct esb_pipe_cfg {
	double fs, lo_hz;
	int workers;
	unsigned int rate_mask;		/* ESB_RATE_MASK_* */
	struct esb_scan_cfg scan;
	struct esb_track_cfg track;
	int include_payload;		/* emit payloads in PCAP, SSE, and tracker JSON (default 1; --no-payloads to strip) */
	int have_cal;
	float cal_db;
	int have_noise;
	float noise_dbm;
	float open_db, strong_db;
	double max_burst_us;
	double drop_s;
	int verbose;
	uint8_t chan_mask[16];
};

struct esb_pipe_stats {
	uint64_t slices, slices_lost;
	uint64_t bursts, bursts_dropped, bursts_lapped, images;
	uint64_t packets, packets_confirmed, duplicates;
	uint64_t converted, located, clock_sets;
	int devices_total, devices_confirmed, queued;
	float floor_dbfs[ESB_NCHAN];
	uint64_t ch_bursts[ESB_NCHAN];
	uint64_t ch_dropped[ESB_NCHAN];
	uint64_t ch_packets[ESB_NCHAN];
};

struct esb_pipe;
typedef void (*esb_pcap_fn)(void *ctx, const uint8_t *rec, size_t len);
typedef void (*esb_event_fn)(void *ctx, const char *json, size_t len);

struct esb_pipe *esb_pipe_new(const struct esb_pipe_cfg *cfg, const struct esb_ring_view *view,
			      esb_pcap_fn on_pcap, esb_event_fn on_event, void *ctx);
void esb_pipe_free(struct esb_pipe *p);
int esb_pipe_start(struct esb_pipe *p, uint64_t from_seq, uint64_t epoch_ns);
void esb_pipe_stop(struct esb_pipe *p);
void esb_pipe_drain(struct esb_pipe *p, uint64_t upto_seq);
void esb_pipe_stats(struct esb_pipe *p, struct esb_pipe_stats *out);
int esb_pipe_take_peak(struct esb_pipe *p);
int esb_pipe_take_clips(struct esb_pipe *p);
int esb_pipe_fix(struct esb_pipe *p, int64_t at, const struct gps_fix *fix);
int64_t esb_pipe_newest(struct esb_pipe *p);
void esb_pipe_gain(struct esb_pipe *p, int64_t at, float less_db);
uint64_t esb_pipe_time_ns(struct esb_pipe *p, int64_t sample);
int esb_pipe_devices_json(struct esb_pipe *p, char *dst, size_t cap);
void esb_pipe_clear_devices(struct esb_pipe *p);
void esb_pipe_set_flags(struct esb_pipe *p, int include_payload, int try_xn297, int try_legacy, int crc8);
void esb_pipe_set_emit_events(struct esb_pipe *p, int enable);

/* ---- HTTP/1.1 + SSE server (esb_http.c) ------------------------------------------------------- */

struct esb_http_stats {
	int listening;
	int sse_clients;
	uint64_t requests;
	uint64_t sse_accepted, sse_dropped, bytes_sent;
};

typedef int (*esb_json_fn)(void *ctx, char *buf, size_t cap);
typedef int (*esb_control_fn)(void *ctx, const char *method, const char *body, char *resp, size_t resp_cap);

struct esb_http;

struct esb_http *esb_http_new(const char *address, int port, size_t ring_bytes,
			      esb_json_fn on_status, esb_json_fn on_devices,
			      esb_control_fn on_control, void *ctx);
int esb_http_start(struct esb_http *h);
void esb_http_stop(struct esb_http *h, int flush_ms);
void esb_http_emit(struct esb_http *h, const char *json, size_t len);
int esb_http_has_clients(const struct esb_http *h);
void esb_http_stats(struct esb_http *h, struct esb_http_stats *out);
int esb_http_port(struct esb_http *h);

/* Embedded SPA (generated by esb/build.py from esb/web/index.html). */
extern const unsigned char esb_web_index_html[];
extern const size_t esb_web_index_html_len;

#endif
