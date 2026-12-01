/* SPDX-License-Identifier: MIT */
/* ExpressLRS 2.4 GHz wideband passive sniffer: shared types, RF constants, and module interfaces. */
#ifndef ELRS_H
#define ELRS_H

#include <complex.h>
#include <stddef.h>
#include <stdint.h>

#include "gps.h"

typedef float _Complex cf;

/* Stream ring geometry (matches w1700k_sdr driver and sniffer/src/front.h). */
#define ELRS_SLICE_SAMPLES 2048
#define ELRS_SLICE_BYTES 8192

/* ISM 2.4 GHz ExpressLRS band (2400.4..2479.4 MHz, 80 channels, 1 MHz spacing). */
#define ELRS_CHANNELS 80
#define ELRS_SYNC_CH 40			/* ELRS 4.x sync channel: freq_count / 2 */
#define ELRS_SYNC_CH_V3 41		/* ELRS 3.x sync channel: (freq_count / 2) + 1 */
#define ELRS_FHSS_LEN 240
#define ELRS_BLOCK_LEN 80
#define ELRS_BASE_HZ 2400400000.0
#define ELRS_STEP_HZ 1000000.0
#define ELRS_DEFAULT_FS 160000000.0
#define ELRS_DEFAULT_LO_HZ 2437900000.0
#define ELRS_DEFAULT_PORT 57013

/* Modem baseband sample rates for on-demand DDC extraction. */
#define ELRS_LORA_BW_HZ 812500.0
#define ELRS_LORA_FS_HZ 1625000.0	/* 2x oversampled LoRa (2 * 812.5 kHz) */
#define ELRS_FLRC_BR_HZ 650000.0
#define ELRS_FLRC_FS_HZ 2600000.0	/* 4x oversampled FLRC GMSK (4 * 650 kbps) */

/* Gain tracking sentinel (matches SNIFF_GAIN_UNKNOWN). */
#define ELRS_GAIN_UNKNOWN (-1.0f)
#define ELRS_GAINS 16
#define ELRS_FIX_KEEPS_S 2.5

/* Decode scheduling modes. */
#define ELRS_MODE_ALL 0			/* decode all ELRS bursts, shed to TLM when behind */
#define ELRS_MODE_TLM 1			/* telemetry + sync + ~3 RC/s trickle for locked links */

/* Modem families. */
#define ELRS_MODEM_FLRC 0
#define ELRS_MODEM_LORA 1
#define ELRS_MODEM_GFSK 2

/* Detector burst duration/bandwidth hints. */
#define ELRS_HINT_BOTH 0
#define ELRS_HINT_FLRC 1
#define ELRS_HINT_LORA 2

/* ELRS 2.4 GHz air rates. */
enum elrs_rate_id {
	ELRS_RATE_F1000 = 0,
	ELRS_RATE_F500,
	ELRS_RATE_D500,
	ELRS_RATE_D250,
	ELRS_RATE_L500,
	ELRS_RATE_L333,
	ELRS_RATE_L250,
	ELRS_RATE_L150,
	ELRS_RATE_L100,
	ELRS_RATE_L50,
	ELRS_RATE_K1000,
	ELRS_RATE_DK500,
	ELRS_RATE_DK250,
	ELRS_RATE_COUNT
};

struct elrs_rate_info {
	const char *name;
	int modem;			/* ELRS_MODEM_FLRC or ELRS_MODEM_LORA */
	int sf;				/* LoRa spreading factor (5..8), 0 for FLRC */
	int cr;				/* LoRa denominator (6 or 8), 0 for FLRC */
	int preamble_syms;		/* LoRa preamble symbols, or 32 for FLRC */
	int interval_us;		/* packet interval in microseconds */
	int ota_bytes;			/* 8 (OTA4) or 13 (OTA8) */
	int hop_interval;		/* packets per hop (2 or 4) */
	int default_tlm;		/* default TLM ratio denominator */
	int toa_us;			/* nominal time-on-air in microseconds */
	int dvda_sends;			/* 1 normal, 2 for D500, 4 for D250 */
	int enum_v3;			/* 3.x sync rateIndex */
	int enum_v4;			/* 4.x sync rfRateEnum */
};

extern const struct elrs_rate_info elrs_rates[ELRS_RATE_COUNT];

static inline double elrs_channel_hz(int ch)
{
	return ELRS_BASE_HZ + ELRS_STEP_HZ * (double)ch;
}

static inline int elrs_gemini_ch(int ch)
{
	return (ch + ELRS_SYNC_CH) % ELRS_CHANNELS;
}

/* ---- stream ring view ------------------------------------------------------------------------- */

struct elrs_ring_view {
	const uint64_t *completed;
	const uint32_t *ctrl;
	const uint8_t *slices;
	uint32_t n_slices, slots;
	int final;
};

static inline uint64_t elrs_ring_completed(const struct elrs_ring_view *v)
{
	return __atomic_load_n(v->completed, __ATOMIC_ACQUIRE);
}

static inline const uint32_t *elrs_ring_slice(const struct elrs_ring_view *v, uint64_t seq)
{
	uint64_t done = elrs_ring_completed(v);
	uint64_t keep = v->n_slices > v->slots + 64 ? (uint64_t)(v->n_slices - v->slots - 64) : 0;

	if (seq >= done || done - seq > keep)
		return NULL;
	if (((v->ctrl[seq % v->n_slices] >> 16) & 0x3fffu) != ELRS_SLICE_BYTES)
		return NULL;
	return (const uint32_t *)(const void *)(v->slices + (seq % v->n_slices) * (uint64_t)ELRS_SLICE_BYTES);
}

/* ---- overflow-safe bounded string builder (proto.c) ------------------------------------------- */

struct elrs_sb {
	char *buf;
	size_t cap;
	size_t len;
	int truncated;
};

void elrs_sb_init(struct elrs_sb *sb, char *buf, size_t cap);
void elrs_sb_puts(struct elrs_sb *sb, const char *s);
void elrs_sb_printf(struct elrs_sb *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void elrs_sb_put_json_str(struct elrs_sb *sb, const char *s);

/* ---- pluggable LI / FLRC permutation table (--li-table) --------------------------------------- */

#define ELRS_LI_BITS_MAX 512

struct elrs_lora_li_entry {
	int active;
	int n_sym;			/* override symbol count (0 = formula) */
	int perm_len;			/* coded bits: perm[k] = index in raw demod bit stream */
	uint16_t perm[ELRS_LI_BITS_MAX];
	int has_whiten;
	uint8_t whiten[16];		/* XOR mask applied to decoded payload bytes */
};

struct elrs_li_table {
	struct elrs_lora_li_entry lora[ELRS_RATE_COUNT];
	int flrc_has_perm;
	int flrc_perm_len;		/* expected 172 for 86*2 coded bits */
	uint16_t flrc_perm[ELRS_LI_BITS_MAX];
	int flrc_has_poly;
	uint8_t flrc_g0, flrc_g1;	/* 7-bit generator polynomials (bit 0 = oldest, bit 6 = newest) */
};

int elrs_li_table_load(struct elrs_li_table *t, const char *path, char *err, size_t err_sz);

/* ---- wideband burst detector (detect.c) ------------------------------------------------------- */

struct elrs_burst {
	int channel;			/* 0..79 */
	int alt;			/* secondary candidate channel, or -1 */
	int hint;			/* ELRS_HINT_BOTH / FLRC / LORA */
	int64_t first, last;		/* capture sample indices */
	float power, floor;		/* channel mean burst power and noise floor (ADC^2 units) */
};

struct elrs_detect_cfg {
	double fs, lo_hz;
	float open_db, strong_db;
};

struct elrs_detect;
typedef void (*elrs_burst_fn)(void *ctx, const struct elrs_burst *b);

struct elrs_detect *elrs_detect_new(const struct elrs_detect_cfg *cfg, elrs_burst_fn fn, void *ctx);
void elrs_detect_free(struct elrs_detect *d);
void elrs_detect_slice(struct elrs_detect *d, uint64_t seq, const uint32_t *words);
void elrs_detect_dc(const struct elrs_detect *d, float *i, float *q);
int elrs_detect_take_peak(struct elrs_detect *d);
int elrs_detect_take_clips(struct elrs_detect *d);
int elrs_detect_stride(const struct elrs_detect *d);
void elrs_detect_reset(struct elrs_detect *d);
float elrs_detect_floor(const struct elrs_detect *d, int ch);
uint64_t elrs_detect_images(const struct elrs_detect *d);

/* ---- on-demand DDC (ddc.c) -------------------------------------------------------------------- */

struct elrs_ddc;

struct elrs_ddc *elrs_ddc_new(const struct elrs_ring_view *v, double fs, double lo_hz);
void elrs_ddc_free(struct elrs_ddc *d);
/* Extract channel [first, last] into `out` at `out_fs` Hz (ELRS_LORA_FS_HZ or ELRS_FLRC_FS_HZ).
 * Returns number of output samples written (<= max_out), sets *out_start_sample to the capture
 * sample corresponding to out[0]. */
int elrs_ddc_extract(struct elrs_ddc *d, int channel, int64_t first, int64_t last, float dc_i, float dc_q,
		     double out_fs, cf *out, int max_out, int64_t *out_start_sample);
int elrs_ddc_lapped(const struct elrs_ddc *d);
int64_t elrs_ddc_converted(const struct elrs_ddc *d);

/* ---- LoRa demodulator (lora.c) ---------------------------------------------------------------- */

struct elrs_lora_pkt {
	uint8_t bytes[13];
	int len;			/* 8 or 13 */
	int rate_id;			/* ELRS_RATE_L500..ELRS_RATE_L50 */
	int sf, cr;
	int fec_uncorr;			/* Hamming(8,4) double-bit uncorrectable codewords (0 = clean) */
	int64_t sample_offset;		/* offset within the 1.625 Msps input buffer */
	int64_t end_offset;		/* end of packet in 1.625 Msps input buffer */
	float snr_db;
	float cfo_hz;
	float power;
};

struct elrs_lora_rx;

struct elrs_lora_rx *elrs_lora_new(const struct elrs_li_table *li);
void elrs_lora_free(struct elrs_lora_rx *rx);
/* Demodulate up to `max_out` LoRa packets from 1.625 Msps baseband samples.
 * rate_mask: bitmask of (1 << rate_id); 0 means try all LoRa rates. */
int elrs_lora_demod(struct elrs_lora_rx *rx, const cf *samples, int n_samples, unsigned int rate_mask,
		    struct elrs_lora_pkt *out, int max_out);

/* ---- FLRC demodulator (flrc.c) ---------------------------------------------------------------- */

struct elrs_flrc_pkt {
	uint8_t bytes[8];
	uint32_t sync_word;		/* 32-bit FLRC sync word, or 16-bit (uid4<<8)|uid5 for LR1121 GFSK */
	int is_gfsk;			/* 0 = SX1280 FLRC 650k, 1 = LR1121 2.4G GFSK 300k (DK500/K1000/DK250) */
	int crc_ok;			/* 1 if hardware CRC16 (FLRC) or ELRS 3.x CRC14 (GFSK); 2 for 4.x GFSK */
	int decoded;			/* 1 if payload decoded, 0 if detect/sync-word only */
	int64_t sample_offset;		/* offset within the 2.6 Msps input buffer */
	int64_t end_offset;
	float snr_db;
	float cfo_hz;
	float power;
};

struct elrs_flrc_rx;

struct elrs_flrc_rx *elrs_flrc_new(const struct elrs_li_table *li);
void elrs_flrc_free(struct elrs_flrc_rx *rx);
/* Demodulate/detect FLRC packets from 2.6 Msps baseband samples. */
int elrs_flrc_demod(struct elrs_flrc_rx *rx, const cf *samples, int n_samples, const uint32_t *known_syncs,
		    int n_known_syncs, struct elrs_flrc_pkt *out, int max_out);
uint16_t elrs_flrc_crc16(const uint8_t *data, size_t len, uint16_t seed);

/* ---- ELRS 3.x / 4.x protocol engine (proto.c) ------------------------------------------------- */

struct elrs_hop_obs {
	int hop_delta;			/* hop steps relative to obs[0] (may be negative or > 240) */
	uint8_t channel;		/* observed channel 0..79 */
};

struct elrs_rx_meta {
	uint64_t t_ns;			/* capture timestamp (ns since epoch) */
	int64_t sample;			/* capture sample index of packet start */
	int64_t end_sample;		/* capture sample index of packet end */
	int channel;			/* 0..79 */
	int rate_id;			/* ELRS_RATE_* */
	float rssi_dbm;
	int have_dbm;
	float rssi_dbfs;
	float snr_db;
	float cfo_hz;
	int has_fix;
	struct gps_fix fix;
};

/* Follow-up telemetry window request returned by proto when a TX packet lands on a TLM slot. */
struct elrs_tlm_req {
	int valid;
	int channel;
	int rate_id;
	int64_t first_sample;
	int64_t last_sample;
};

struct elrs_proto;
typedef void (*elrs_event_fn)(void *ctx, const char *json, size_t len);

/* Exact protocol primitives (also exposed for unit tests). */
void elrs_fhss_generate(uint32_t seed, uint8_t seq[ELRS_FHSS_LEN]);
void elrs_fhss_generate_ver(uint32_t seed, int version, uint8_t seq[ELRS_FHSS_LEN]);
uint16_t elrs_crc14_calc(const uint8_t *data, size_t len, uint16_t init);
uint16_t elrs_crc14_recover_init(const uint8_t *pkt, int len);
uint16_t elrs_crc16_calc(const uint8_t *data, size_t len, uint16_t init);
uint16_t elrs_crc16_recover_init(const uint8_t *pkt, int len);
uint8_t elrs_crsf_crc8(const uint8_t *data, size_t len);
int elrs_seed_search(uint8_t uid4, uint8_t uid5, int version, int known_uid4_top2, int known_uid3,
		     uint8_t uid3_val, const struct elrs_hop_obs *obs, int n_obs,
		     uint32_t *out_seed, int *out_phase);
int elrs_seed_search_ex(uint8_t uid4, uint8_t uid5, int version, int known_uid4_top2, int known_uid3,
			uint8_t uid3_val, int gemini, const struct elrs_hop_obs *obs, int n_obs,
			uint32_t *out_seed, int *out_phase);

struct elrs_proto *elrs_proto_new(double fs, elrs_event_fn emit, void *ctx);
void elrs_proto_free(struct elrs_proto *p);
void elrs_proto_feed_lora(struct elrs_proto *p, const struct elrs_lora_pkt *pkt, const struct elrs_rx_meta *meta,
			  struct elrs_tlm_req *tlm_req);
void elrs_proto_feed_flrc(struct elrs_proto *p, const struct elrs_flrc_pkt *pkt, const struct elrs_rx_meta *meta,
			  struct elrs_tlm_req *tlm_req);
/* Scheduling query: returns 1 if this burst should be decoded under shed/TLM-only policy, 0 to shed. */
int elrs_proto_should_decode(struct elrs_proto *p, int channel, int64_t sample, int tlm_only);
int elrs_proto_should_decode_ex(struct elrs_proto *p, int channel, int64_t sample, int tlm_only,
				int is_gemini_pair);
/* Check if (channel, sample) matches a locked link's predicted hop; returns 1 if matched and fills
 * *out_modem and *out_rate_mask (bitmask of all matching locked links' rates). */
int elrs_proto_match_locked(struct elrs_proto *p, int channel, int64_t sample,
			    int *out_has_lora, int *out_has_flrc, unsigned int *out_lora_mask,
			    int *out_any_locked);
/* Collect currently known FLRC sync words for coherent correlation. */
int elrs_proto_known_flrc_syncs(struct elrs_proto *p, uint32_t *dst, int max_dst);
/* Emit due targeted hop windows for weak locked LoRa links (SNR < 5 dB, below FFT burst floor). */
int elrs_proto_due_weak_hops(struct elrs_proto *p, int64_t now_sample, int tlm_only,
			     struct elrs_tlm_req *out, int max_out);
/* Control operations. */
void elrs_proto_set_priority(struct elrs_proto *p, uint32_t uid45, int priority);
void elrs_proto_clear(struct elrs_proto *p);
/* Format tracked links array as JSON into dst; returns bytes written. */
int elrs_proto_links_json(struct elrs_proto *p, char *dst, size_t cap);
void elrs_proto_counts(struct elrs_proto *p, uint64_t *packets, uint64_t *locked, uint64_t *tlm_frames,
		       uint64_t *crsf_frames, uint64_t *mavlink_frames, int *active_links);

/* ---- pipeline (elrs_pipe.c) ------------------------------------------------------------------- */

struct elrs_pipe_cfg {
	double fs, lo_hz;
	int workers;
	int mode;			/* ELRS_MODE_ALL or ELRS_MODE_TLM */
	int have_cal;
	float cal_db;
	int have_noise;
	float noise_dbm;
	float open_db, strong_db;
	double shed_s, drop_s;
	int verbose;
	struct elrs_li_table li;
};

struct elrs_pipe_stats {
	uint64_t slices, slices_lost;
	uint64_t bursts, bursts_shed, bursts_dropped, bursts_lapped, images;
	uint64_t lora_pkts, flrc_pkts, tlm_windows, sync_scans;
	uint64_t packets, links_locked, tlm_frames, crsf_frames, mavlink_frames;
	uint64_t converted, located, clock_sets;
	int active_links, queued, mode;
	float floor_dbfs[ELRS_CHANNELS];
};

struct elrs_pipe;

struct elrs_pipe *elrs_pipe_new(const struct elrs_pipe_cfg *cfg, const struct elrs_ring_view *view,
				elrs_event_fn emit, void *ctx);
void elrs_pipe_free(struct elrs_pipe *p);
int elrs_pipe_start(struct elrs_pipe *p, uint64_t from_seq, uint64_t epoch_ns);
void elrs_pipe_stop(struct elrs_pipe *p);
void elrs_pipe_drain(struct elrs_pipe *p, uint64_t upto_seq);
void elrs_pipe_stats(struct elrs_pipe *p, struct elrs_pipe_stats *out);
int elrs_pipe_take_peak(struct elrs_pipe *p);
int elrs_pipe_take_clips(struct elrs_pipe *p);
int elrs_pipe_fix(struct elrs_pipe *p, int64_t at, const struct gps_fix *fix);
int64_t elrs_pipe_newest(struct elrs_pipe *p);
void elrs_pipe_gain(struct elrs_pipe *p, int64_t at, float less_db);
uint64_t elrs_pipe_time_ns(struct elrs_pipe *p, int64_t sample);
void elrs_pipe_set_mode(struct elrs_pipe *p, int mode);
void elrs_pipe_set_priority(struct elrs_pipe *p, uint32_t uid45, int priority);
void elrs_pipe_clear_links(struct elrs_pipe *p);
int elrs_pipe_links_json(struct elrs_pipe *p, char *dst, size_t cap);

/* ---- HTTP/1.1 + SSE server (http.c) ----------------------------------------------------------- */

struct elrs_http_stats {
	int listening;
	int sse_clients;
	uint64_t requests;
	uint64_t sse_accepted, sse_dropped, bytes_sent;
};

/* Callback to render GET /api/status JSON; returns length written. */
typedef int (*elrs_status_fn)(void *ctx, char *buf, size_t cap);
/* Callback to handle POST/GET /api/control; body is NUL-terminated (empty for GET).
 * Returns HTTP status code (200 or 400) and writes JSON response into resp. */
typedef int (*elrs_control_fn)(void *ctx, const char *method, const char *body, char *resp, size_t resp_cap);

struct elrs_http;

struct elrs_http *elrs_http_new(const char *address, int port, size_t ring_bytes,
				elrs_status_fn on_status, elrs_control_fn on_control, void *ctx);
int elrs_http_start(struct elrs_http *h);
void elrs_http_stop(struct elrs_http *h, int flush_ms);
void elrs_http_emit(struct elrs_http *h, const char *json, size_t len);
int elrs_http_has_clients(const struct elrs_http *h);
void elrs_http_stats(struct elrs_http *h, struct elrs_http_stats *out);
int elrs_http_port(struct elrs_http *h);

/* Embedded SPA (generated by elrs/build.py from elrs/web/index.html). */
extern const unsigned char elrs_web_index_html[];
extern const size_t elrs_web_index_html_len;

#endif
