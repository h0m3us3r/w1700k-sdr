/* SPDX-License-Identifier: MIT */
/* DJI OcuSync DroneID (RemoteID) wideband passive tracker:
 * shared types, OFDM/ZC/Turbo/DUML constants, bounded string builder, and module APIs.
 */
#ifndef DRONEID_H
#define DRONEID_H

#include <complex.h>
#include <stddef.h>
#include <stdint.h>

#include "gps.h"

typedef float _Complex cf;

/* Stream ring geometry (matches w1700k_sdr driver and sniffer/src/front.h). */
#define DID_SLICE_SAMPLES 2048
#define DID_SLICE_BYTES 8192

/* Defaults: 2.4 GHz ISM (band 0) at 160 Msps centered at 2442 MHz; HTTP+SSE on 57016. */
#define DID_DEFAULT_FS 160000000.0
#define DID_DEFAULT_LO_HZ 2442000000.0
#define DID_DEFAULT_PORT 57016

/* OcuSync DroneID OFDM PHY parameters (NDSS 2023 / RUB-SysSec / droneid-native). */
#define DID_BASEBAND_FS 15360000.0	/* 15.36 Msps baseband */
#define DID_FFT_SIZE 1024		/* 15 kHz subcarrier spacing */
#define DID_SUBCARRIER_SP_HZ 15000.0
#define DID_DATA_SC 600			/* 600 active data subcarriers (-300..-1, +1..+300) */
#define DID_ZC_LEN 601			/* 601-point Zadoff-Chu sequence (incl. DC) */
#define DID_ZC_ROOT_SYM4 600		/* Symbol 4 (0-based 3) ZC root */
#define DID_ZC_ROOT_SYM6 147		/* Symbol 6 (0-based 5) ZC root */
#define DID_CP_LONG 80			/* First & last symbol CP */
#define DID_CP_SHORT 72			/* Interior symbol CP */
#define DID_SYM_LONG (DID_FFT_SIZE + DID_CP_LONG)	/* 1104 samples */
#define DID_SYM_SHORT (DID_FFT_SIZE + DID_CP_SHORT)	/* 1096 samples */
#define DID_FRAME9_SAMPLES 9880		/* 9*1024 + 7*72 + 2*80 = 9880 (643.23 us) */
#define DID_FRAME8_SAMPLES 8776		/* 8-symbol legacy / Mini 3 Pro (571.35 us) */
#define DID_DATA_SYMS 6			/* 6 QPSK data symbols -> 6 * 600 * 2 = 7200 coded bits */
#define DID_CODED_BITS 7200
#define DID_GOLD_C_INIT 0x12345678u

/* LTE Turbo code parameters (3GPP TS 36.212 Table 5.1.3-3, i=104). */
#define DID_TURBO_K 1408		/* 176 bytes info block */
#define DID_TURBO_F1 43
#define DID_TURBO_F2 88
#define DID_TURBO_D (DID_TURBO_K + 4)	/* 1412 with 4 tail bits */

/* 91-byte DUML FlightRegInfo payload + CRC-16/KERMIT (poly 0x1021 ref, init 0x3692). */
#define DID_PAYLOAD_BYTES 91
#define DID_CRC_INIT 0x3692u

/* Gain tracking sentinel & limits. */
#define DID_GAIN_UNKNOWN (-1.0f)
#define DID_GAINS 16
#define DID_FIX_KEEPS_S 2.5

/* Passive RF link classification (prevents controller-only false confirmations). */
enum did_rf_state {
	DID_RF_AMBIENT = 0,
	DID_RF_CONTROLLER_ONLY = 1,	/* narrowband 1.4-2 MHz FHSS C2 without wideband downlink */
	DID_RF_LINKED = 2		/* wideband OFDM downlink and/or decoded DroneID active */
};

/* ---- stream ring view ------------------------------------------------------------------------- */

struct did_ring_view {
	const uint64_t *completed;
	const uint32_t *ctrl;
	const uint8_t *slices;
	uint32_t n_slices, slots;
	int final;
};

static inline uint64_t did_ring_completed(const struct did_ring_view *v)
{
	return __atomic_load_n(v->completed, __ATOMIC_ACQUIRE);
}

static inline const uint32_t *did_ring_slice(const struct did_ring_view *v, uint64_t seq)
{
	uint64_t done = did_ring_completed(v);
	uint64_t keep = v->n_slices > v->slots + 64 ? (uint64_t)(v->n_slices - v->slots - 64) : 0;

	if (seq >= done || done - seq > keep)
		return NULL;
	if (((v->ctrl[seq % v->n_slices] >> 16) & 0x3fffu) != DID_SLICE_BYTES)
		return NULL;
	return (const uint32_t *)(const void *)(v->slices + (seq % v->n_slices) * (uint64_t)DID_SLICE_BYTES);
}

/* ---- overflow-safe bounded string builder (did_duml.c) ---------------------------------------- */

struct did_sb {
	char *buf;
	size_t cap;
	size_t len;
	int truncated;
};

void did_sb_init(struct did_sb *sb, char *buf, size_t cap);
void did_sb_puts(struct did_sb *sb, const char *s);
void did_sb_printf(struct did_sb *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void did_sb_put_json_str(struct did_sb *sb, const char *s);

/* ---- 91-byte DUML payload parser & tracker (did_duml.c) --------------------------------------- */

struct did_packet {
	uint8_t raw[DID_PAYLOAD_BYTES];
	uint8_t pkt_len;
	uint8_t unk;
	uint8_t version;
	uint16_t seq_num;
	uint16_t state_info;
	char serial[17];		/* null-terminated ASCII serial number */
	double lon_deg, lat_deg;	/* aircraft position (degrees) */
	double alt_m;			/* MSL altitude (m) */
	double height_m;		/* height above takeoff (m) */
	double v_north_mps;		/* north velocity (m/s) */
	double v_east_mps;		/* east velocity (m/s) */
	double v_up_mps;		/* up velocity (m/s) */
	double yaw_deg;			/* heading / yaw (degrees) */
	uint64_t gps_time_ms;		/* GPS timestamp (ms since Unix epoch) */
	double app_lat_deg, app_lon_deg;	/* operator/pilot app coordinates */
	double home_lat_deg, home_lon_deg;	/* takeoff / RTH home point */
	uint8_t product_type;
	uint8_t uuid_len;
	uint8_t uuid[20];
	uint16_t crc16;
	/* Decoded state_info convenience flags. */
	int serial_valid, private_mode, home_valid, uuid_valid;
	int motor_on, in_air, gps_valid, alt_valid, height_valid, vel_valid, yaw_valid;
};

struct did_rx_meta {
	uint64_t t_ns;
	double center_hz;
	double cfo_hz;
	float rssi_dbfs, noise_dbfs;
	float rssi_dbm, noise_dbm;
	int have_dbm;
	float zc_snr_db;
	int n_symbols;			/* 8 or 9 */
	int used_turbo;			/* 0 = fast hard-decision systematic, 1 = max-log-MAP Turbo */
	int turbo_iters;
	int crc24a_ok;			/* 1 = 3GPP LTE CRC-24A over 176-byte transport block valid */
	int phase_rot;			/* 0..3 (or -1 if ZC-equalized) */
	int frame_offset;		/* 15.36 Msps sample offset of frame start in decoded burst */
	int has_fix;
	struct gps_fix fix;
};

uint16_t did_crc16(const uint8_t *data, size_t len);
uint32_t did_crc24a(const uint8_t *data, size_t len);
int did_duml_parse(const uint8_t *raw, size_t len, struct did_packet *out);
const char *did_product_name(uint8_t product_type);

#define DID_TRACK_MAX 128

struct did_tracker;

struct did_tracker *did_track_new(double expire_ms);
void did_track_free(struct did_tracker *t);
void did_track_clear(struct did_tracker *t);
void did_track_add(struct did_tracker *t, const struct did_packet *p, const struct did_rx_meta *m);
void did_track_expire(struct did_tracker *t, uint64_t now_ns);
int did_track_count(struct did_tracker *t);
int did_track_json(struct did_tracker *t, char *buf, size_t cap, uint64_t now_ns);
int did_packet_json(const struct did_packet *p, const struct did_rx_meta *m, char *buf, size_t cap);

/* ---- LTE Turbo encoder/decoder & rate matching (did_turbo.c) ---------------------------------- */

/* Encode `K=1408` bits (176 bytes, MSB-first per byte) into `E=7200` rate-matched coded bits.
 * Used by tests/self-checks and matches 3GPP TS 36.212 §5.1.3.2 & §5.1.4.1 exactly. */
void did_turbo_encode(const uint8_t *info_bytes, uint8_t *coded_bits_7200);

/* Reusable heap workspace for Turbo decode (keeps worker thread stack well under musl's 128 KiB). */
struct did_turbo_ws;
struct did_turbo_ws *did_turbo_ws_new(void);
void did_turbo_ws_free(struct did_turbo_ws *ws);

/* Fast-path systematic hard decision + max-log-MAP LTE Turbo decoder fallback.
 * `llr_7200`: soft LLRs (>0 => bit 0, <0 => bit 1) after Gold descrambling.
 * Returns 1 if a valid 91-byte DUML CRC-16 frame was recovered into `out_91`, 0 otherwise. */
int did_turbo_decode_ex(struct did_turbo_ws *ws, const float *llr_7200, int max_iters,
			uint8_t out_91[DID_PAYLOAD_BYTES], int *used_turbo, int *iters_done,
			int *crc24a_ok);
int did_turbo_decode_ws(struct did_turbo_ws *ws, const float *llr_7200, int max_iters,
			uint8_t out_91[DID_PAYLOAD_BYTES], int *used_turbo, int *iters_done);
int did_turbo_decode(const float *llr_7200, int max_iters, uint8_t out_91[DID_PAYLOAD_BYTES],
		     int *used_turbo, int *iters_done);

/* ---- OFDM / Zadoff-Chu synchronization & QPSK demapper (did_ofdm.c) --------------------------- */

struct did_ofdm;

struct did_ofdm *did_ofdm_new(int max_icfo_bins, int turbo_iters);
void did_ofdm_free(struct did_ofdm *o);
void did_ofdm_set_turbo_iters(struct did_ofdm *o, int turbo_iters);

/* Generate frequency-domain ZC sequence of length 601 (root u, DC index 300 zeroed) and
 * 3GPP Gold sequence of length 7200 (c_init = 0x12345678). */
void did_zc_seq(int root, cf out_601[DID_ZC_LEN]);
void did_gold_seq(uint32_t c_init, uint8_t out_7200[DID_CODED_BITS]);

/* Decode a conditioned 15.36 Msps baseband burst `iq[0..nsamp-1]`.
 * Returns:
 *    1 on valid CRC-16 DroneID decode (filling `pkt` and `meta` PHY fields),
 *    0 when ZC600/ZC147 synchronization failed,
 *   -1 when ZC synchronized cleanly but Turbo/DUML CRC validation failed. */
int did_ofdm_decode(struct did_ofdm *o, const cf *iq, int nsamp, struct did_packet *pkt,
		    struct did_rx_meta *meta);

/* ---- Stage 1 wideband burst & link-state detector (did_detect.c) ------------------------------ */

struct did_burst {
	int64_t first, last;		/* capture sample indices */
	double center_hz;		/* estimated burst center frequency (Hz) */
	double bw_hz;			/* estimated occupied bandwidth (Hz) */
	float power, floor;		/* linear ADC^2 power & noise floor */
	float n_bins;			/* average FFT bin count summed into power/floor */
};

struct did_detect_cfg {
	double fs, lo_hz;
	float open_db;			/* burst threshold above noise floor (default 6.0 dB) */
	double min_us, max_us;		/* DroneID duration gate (default 480..850 us) */
};

struct did_detect;
typedef void (*did_burst_fn)(void *ctx, const struct did_burst *b);

struct did_detect *did_detect_new(const struct did_detect_cfg *cfg, did_burst_fn cb, void *ctx);
void did_detect_free(struct did_detect *d);
void did_detect_slice(struct did_detect *d, uint64_t seq, const uint32_t *words);
void did_detect_reset(struct did_detect *d);
void did_detect_set_lo(struct did_detect *d, double lo_hz);
void did_detect_dc(const struct did_detect *d, float *i, float *q);
int did_detect_take_peak(struct did_detect *d);
int did_detect_take_clips(struct did_detect *d);
int did_detect_stride(const struct did_detect *d);
uint64_t did_detect_images(const struct did_detect *d);
float did_detect_floor(const struct did_detect *d);
void did_detect_rf_activity(const struct did_detect *d, uint64_t *nb_bursts, uint64_t *wb_bursts,
			    int64_t *last_nb_sample, int64_t *last_wb_sample);

/* ---- Stage 1b anti-aliased DDC + Lanczos-3 resampler to 15.36 Msps (did_ddc.c) ---------------- */

struct did_ddc;

struct did_ddc *did_ddc_new(const struct did_ring_view *v, double fs, double lo_hz);
void did_ddc_free(struct did_ddc *d);
void did_ddc_set_lo(struct did_ddc *d, double lo_hz);
/* Extract burst [first, last] centered at `center_hz`, shift to baseband, anti-alias filter
 * (10 MHz passband), and resample to exact 15.36 Msps via Lanczos-3 FIR.
 * Returns number of 15.36 Msps samples written (<= max_out). */
int did_ddc_extract(struct did_ddc *d, double center_hz, int64_t first, int64_t last,
		    float dc_i, float dc_q, cf *out, int max_out, int64_t *out_start_sample,
		    double *coarse_cfo_hz, double *measured_bw_hz);
int did_ddc_lapped(const struct did_ddc *d);
int64_t did_ddc_converted(const struct did_ddc *d);

/* ---- Multi-worker pipeline (did_pipe.c) ------------------------------------------------------- */

struct did_pipe_cfg {
	double fs, lo_hz;
	int workers;
	int max_icfo_bins;		/* ±m * 15 kHz search span (default 10 = ±150 kHz) */
	int turbo_iters;		/* max-log-MAP fallback iterations (default 8) */
	int have_cal;
	float cal_db;
	int have_noise;
	float noise_dbm;
	float open_db;
	double drop_s;
	double expire_ms;
	int verbose;
};

struct did_pipe_stats {
	uint64_t slices, slices_lost;
	uint64_t bursts, bursts_dropped, bursts_lapped, images;
	uint64_t bw_rejected, zc_missed, crc_failed;
	uint64_t packets, fast_decodes, turbo_decodes, duplicates;
	uint64_t nb_c2_bursts, wb_ofdm_bursts;
	uint64_t converted, located, clock_sets;
	int drones_active, queued;
	enum did_rf_state rf_state;
};

struct did_pipe;
typedef void (*did_event_fn)(void *ctx, const char *json, size_t len);

struct did_pipe *did_pipe_new(const struct did_pipe_cfg *cfg, const struct did_ring_view *view,
			      did_event_fn on_event, void *ctx);
void did_pipe_free(struct did_pipe *p);
int did_pipe_start(struct did_pipe *p, uint64_t from_seq, uint64_t epoch_ns);
void did_pipe_stop(struct did_pipe *p);
void did_pipe_set_lo(struct did_pipe *p, double lo_hz);
void did_pipe_drain(struct did_pipe *p, uint64_t upto_seq);
void did_pipe_stats(struct did_pipe *p, struct did_pipe_stats *out);
int did_pipe_take_peak(struct did_pipe *p);
int did_pipe_take_clips(struct did_pipe *p);
int did_pipe_fix(struct did_pipe *p, int64_t at, const struct gps_fix *fix);
int64_t did_pipe_newest(struct did_pipe *p);
void did_pipe_gain(struct did_pipe *p, int64_t at, float less_db);
uint64_t did_pipe_time_ns(struct did_pipe *p, int64_t sample);
int did_pipe_drones_json(struct did_pipe *p, char *dst, size_t cap);
void did_pipe_clear_drones(struct did_pipe *p);
void did_pipe_set_turbo_iters(struct did_pipe *p, int iters);

/* ---- HTTP/1.1 + SSE server (did_http.c) ------------------------------------------------------- */

struct did_http_stats {
	int listening;
	int sse_clients;
	uint64_t requests;
	uint64_t sse_accepted, sse_dropped, bytes_sent;
};

typedef int (*did_json_fn)(void *ctx, char *buf, size_t cap);
typedef int (*did_control_fn)(void *ctx, const char *method, const char *body, char *resp, size_t resp_cap);

struct did_http;

struct did_http *did_http_new(const char *address, int port, size_t ring_bytes,
			      did_json_fn on_status, did_json_fn on_drones,
			      did_control_fn on_control, void *ctx);
int did_http_start(struct did_http *h);
void did_http_stop(struct did_http *h, int flush_ms);
void did_http_emit(struct did_http *h, const char *json, size_t len);
int did_http_has_clients(const struct did_http *h);
void did_http_stats(struct did_http *h, struct did_http_stats *out);
int did_http_port(struct did_http *h);

extern const unsigned char did_web_index_html[];
extern const size_t did_web_index_html_len;

#endif
