/* SPDX-License-Identifier: MIT */
#ifndef W1700K_GPSD_H
#define W1700K_GPSD_H

#include <stddef.h>
#include <stdint.h>

#define GPSD_MAX_SATS       128
#define GPSD_MAX_RTCM_TYPES 32
#define GPSD_RAW_TAIL       40
#define GPSD_RAW_LINE_MAX   192
#define GPSD_SURVEY_PTS     64
#define GPSD_AGC_HIST       60
#define GPSD_JAM_BINS       200

enum gps_op_mode {
	GPS_MODE_WAAS = 0,     /* SBAS/WAAS ON, RTCM3 OFF (default) */
	GPS_MODE_STANDARD = 1, /* Standalone L1, SBAS OFF, RTCM3 OFF */
	GPS_MODE_RTK_MSM4 = 2, /* RTCM3 MSM4 + Ephemeris ON (while running) */
	GPS_MODE_RTK_MSM7 = 3, /* RTCM3 MSM7 + Ephemeris ON (while running) */
	GPS_MODE_RTK_BASE = 4, /* RTCM3 MSM7 + Ephemeris + 1005 ARP ON */
};

struct sat_info {
	int active;
	char talker[3];     /* "GP", "GL", "GA", "GB", "GQ" */
	int prn;
	int sig_id;         /* NMEA 4.11 signal ID (0 if absent) */
	int elev;           /* -1 if unknown */
	int azim;           /* -1 if unknown */
	int snr;            /* 0..99 dB-Hz, -1 if not tracked */
	int used;           /* 1 if listed in active GSA */
	uint64_t last_ms;
};

struct gsa_used {
	int sys_id;         /* NMEA 4.11 system ID: 1=GPS, 2=GLO, 3=GAL, 4=BDS, 5=QZSS */
	int prns[12];
	int count;
	uint64_t last_ms;
};

struct rtcm_stat {
	int used;
	uint16_t msg_type;
	uint64_t count;
	uint32_t last_len;
	uint64_t last_ms;
};

struct survey_pt {
	float dn_m;
	float de_m;
};

struct pair_ack {
	int cmd_id;
	int result;         /* 0=ok, 1=processing, 2=fail, 3=unsupported, 4=param err */
	uint64_t last_ms;
};

typedef void (*nmea_line_cb)(void *ctx, const char *line, size_t len);
typedef void (*pair_ack_cb)(void *ctx, int cmd_id, int result);
typedef void (*rtcm_frame_cb)(void *ctx, const uint8_t *frame, size_t len);
typedef void (*jam_done_cb)(void *ctx);

struct gnss_state {
	/* Fix & Position */
	int have_fix;
	int fix_quality;    /* 0=none, 1=GPS, 2=DGPS/WAAS, 4=RTK fix, 5=RTK float */
	int fix_dims;       /* 1=no fix, 2=2D, 3=3D */
	int rmc_valid;
	double lat;
	double lon;
	double alt_msl;
	double geoid_sep;
	int have_alt;
	int have_geoid;
	int sats_used_gga;
	char utc_time[16];  /* "HH:MM:SS.sss" */
	char utc_date[16];  /* "YYYY-MM-DD" */
	int64_t utc_epoch_ms;
	int64_t clock_off_ms;
	int have_clock_off;

	/* Precision & Error Ellipsoid */
	double pdop, hdop, vdop;
	double gst_rms, gst_maj, gst_min, gst_orient;
	double gst_lat_sd, gst_lon_sd, gst_alt_sd;
	int have_gst;
	double epe_h, epe_v;
	int have_epe;

	/* Kinematics */
	double speed_knots, speed_kmh, speed_ms;
	double course_true, course_mag;
	int have_course;

	/* Satellites */
	struct sat_info sats[GPSD_MAX_SATS];
	struct gsa_used gsa[8];

	/* Static Survey Averager */
	uint64_t survey_count;
	double survey_wsum;
	double survey_lat_w, survey_lon_w, survey_alt_w;
	double survey_lat, survey_lon, survey_alt;
	double survey_lat_min, survey_lat_max;
	double survey_lon_min, survey_lon_max;
	struct survey_pt survey_pts[GPSD_SURVEY_PTS];
	int survey_pt_head;
	int survey_pt_count;

	/* AG3352 Hardware & PAIR Telemetry */
	char fw_version[64];
	char fw_band[8];    /* "S" = L1, "D" = dual */
	char fw_nav[8];     /* "N" = standard, "R" = RTK */
	int constellations[6]; /* GPS, GLO, GAL, BDS, QZSS, NavIC */
	int have_constellations;
	int hw_rate_ms;     /* reported by PAIR051 */
	int hw_sbas;        /* reported by PAIR411 (-1 unknown, 0 off, 1 on) */
	int hw_dgps;        /* reported by PAIR401 (-1 unknown, 0 off, 1 RTCM, 2 SBAS) */
	int hw_rtcm_mode;   /* reported by PAIR433 (-2 unknown, -1 off, 1 MSM4, 2 MSM7) */
	int hw_rtcm_1005;   /* reported by PAIR435 (-1 unknown, 0/1) */
	int hw_rtcm_ephem;  /* reported by PAIR437 (-1 unknown, 0/1) */
	int hw_baud;        /* reported by PAIR865 */
	int hw_aic;         /* reported by PAIR075 (-1 unknown, 0 off, 1 on) */
	struct pair_ack last_ack;

	/* RF Interference / AGC ($PAIR357 -> $PAIRAGC) & Jamming Scanner ($PAIR392 -> $PAIRJAM) */
	int agc_valid;
	uint32_t agc_tick;
	int agc_adc[4];
	int agc_lna;
	int agc_pga;
	int agc_lock;
	uint64_t agc_last_ms;
	uint16_t agc_hist[GPSD_AGC_HIST];
	int agc_hist_head;
	int agc_hist_count;

	int jam_scanning;
	int jam_err;
	int jam_band;       /* 0=GPS L1, 1=GLO G1, 2=BDS B1I */
	uint64_t jam_start_hz;
	uint32_t jam_step_hz;
	uint32_t jam_bw_hz;
	int jam_sweeps_total;
	int jam_sweeps_done;
	uint16_t jam_bins[GPSD_JAM_BINS];
	int jam_bin_count;
	uint16_t jam_floor;
	uint16_t jam_peak;
	double jam_peak_mhz;
	double jam_peak_db;
	uint64_t jam_req_ms;
	uint64_t jam_last_ms;

	/* Desired operator controls */
	enum gps_op_mode mode;
	int rate_ms;

	/* RTCM3 Binary Frame Telemetry */
	uint64_t rtcm_frames;
	uint64_t rtcm_bytes;
	uint64_t rtcm_bad_crc;
	struct rtcm_stat rtcm_types[GPSD_MAX_RTCM_TYPES];

	/* NMEA Counters & Raw Tail */
	uint64_t nmea_sentences;
	uint64_t nmea_bad_csum;
	uint64_t cnt_gga, cnt_gll, cnt_gsa, cnt_gsv, cnt_rmc, cnt_vtg, cnt_zda, cnt_gst, cnt_epe, cnt_pair;
	char raw_tail[GPSD_RAW_TAIL][GPSD_RAW_LINE_MAX];
	int raw_tail_head;
	int raw_tail_count;

	/* Demuxer state (NMEA ASCII + RTCM3 0xD3 binary) */
	int in_rtcm;
	uint8_t rtcm_buf[1040];
	size_t rtcm_len;
	size_t rtcm_want;
	char nmea_buf[512];
	size_t nmea_len;
	int nmea_active;

	/* Callbacks */
	nmea_line_cb on_nmea;
	pair_ack_cb on_ack;
	rtcm_frame_cb on_rtcm;
	jam_done_cb on_jam_done;
	void *cb_ctx;
	int dirty;
	uint64_t last_fix_ms;
	uint64_t last_rx_ms;
};

/* parser.c */
void gnss_init(struct gnss_state *st);
void gnss_reset_survey(struct gnss_state *st);
void gnss_feed(struct gnss_state *st, const uint8_t *data, size_t len, uint64_t now_ms);
void gnss_prune_sats(struct gnss_state *st, uint64_t now_ms);
const char *gps_mode_name(enum gps_op_mode m);
int gps_mode_parse(const char *s, enum gps_op_mode *out);
const char *rtcm_msg_name(uint16_t type);
const char *nmea_sig_name(const char *talker, int sig_id);

/* Embedded SPA (generated web_assets.c) */
extern const unsigned char gps_web_index_html[];
extern const size_t gps_web_index_html_len;

#endif
