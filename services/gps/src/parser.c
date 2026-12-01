/* SPDX-License-Identifier: MIT
 * Zero-dependency NMEA 4.11 + Airoha $PAIR + RTCM 3.x (CRC-24Q) demuxer and parser.
 */
#define _GNU_SOURCE
#include "gpsd.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

const char *gps_mode_name(enum gps_op_mode m)
{
	switch (m) {
	case GPS_MODE_STANDARD: return "standard";
	case GPS_MODE_RTK_MSM4: return "rtk_msm4";
	case GPS_MODE_RTK_MSM7: return "rtk_msm7";
	case GPS_MODE_RTK_BASE: return "rtk_base";
	case GPS_MODE_WAAS:
	default:                return "waas";
	}
}

int gps_mode_parse(const char *s, enum gps_op_mode *out)
{
	if (!s || !out) return -1;
	if (!strcmp(s, "waas"))     { *out = GPS_MODE_WAAS;     return 0; }
	if (!strcmp(s, "standard")) { *out = GPS_MODE_STANDARD; return 0; }
	if (!strcmp(s, "rtk_msm4")) { *out = GPS_MODE_RTK_MSM4; return 0; }
	if (!strcmp(s, "rtk_msm7")) { *out = GPS_MODE_RTK_MSM7; return 0; }
	if (!strcmp(s, "rtk_base")) { *out = GPS_MODE_RTK_BASE; return 0; }
	return -1;
}

const char *rtcm_msg_name(uint16_t t)
{
	switch (t) {
	case 1005: return "Station ARP (XYZ)";
	case 1006: return "Station ARP + Height";
	case 1019: return "GPS Ephemeris";
	case 1020: return "GLONASS Ephemeris";
	case 1042: return "BeiDou Ephemeris";
	case 1044: return "QZSS Ephemeris";
	case 1045: return "Galileo F/NAV Eph";
	case 1046: return "Galileo I/NAV Eph";
	case 1074: return "GPS MSM4";
	case 1075: return "GPS MSM5";
	case 1077: return "GPS MSM7";
	case 1084: return "GLONASS MSM4";
	case 1085: return "GLONASS MSM5";
	case 1087: return "GLONASS MSM7";
	case 1094: return "Galileo MSM4";
	case 1095: return "Galileo MSM5";
	case 1097: return "Galileo MSM7";
	case 1114: return "QZSS MSM4";
	case 1117: return "QZSS MSM7";
	case 1124: return "BeiDou MSM4";
	case 1125: return "BeiDou MSM5";
	case 1127: return "BeiDou MSM7";
	case 1230: return "GLONASS Code-Phase Bias";
	default:   return "RTCM3 Message";
	}
}

const char *nmea_sig_name(const char *talker, int sig_id)
{
	if (!talker) return "L1";
	if (!strcmp(talker, "GP")) {
		if (sig_id == 1) return "L1 C/A";
		if (sig_id == 6) return "L2C";
		if (sig_id == 7 || sig_id == 8) return "L5";
		return "L1";
	}
	if (!strcmp(talker, "GL")) return sig_id == 3 ? "G2" : "G1 OF";
	if (!strcmp(talker, "GA")) {
		if (sig_id == 7) return "E1 BC";
		if (sig_id == 1) return "E5a";
		if (sig_id == 2) return "E5b";
		return "E1";
	}
	if (!strcmp(talker, "GB") || !strcmp(talker, "BD")) {
		if (sig_id == 1) return "B1I";
		if (sig_id == 3) return "B1C";
		if (sig_id == 5) return "B2a";
		return "B1";
	}
	if (!strcmp(talker, "GQ")) return sig_id == 7 ? "L5" : "L1 C/A";
	return "L1";
}

void gnss_reset_survey(struct gnss_state *st)
{
	st->survey_count = 0;
	st->survey_wsum = 0.0;
	st->survey_lat_w = st->survey_lon_w = st->survey_alt_w = 0.0;
	st->survey_lat = st->survey_lon = st->survey_alt = 0.0;
	st->survey_lat_min = st->survey_lat_max = 0.0;
	st->survey_lon_min = st->survey_lon_max = 0.0;
	st->survey_pt_head = 0;
	st->survey_pt_count = 0;
}

void gnss_init(struct gnss_state *st)
{
	memset(st, 0, sizeof(*st));
	st->mode = GPS_MODE_WAAS;
	st->rate_ms = 1000;
	st->hw_sbas = -1;
	st->hw_dgps = -1;
	st->hw_rtcm_mode = -2;
	st->hw_rtcm_1005 = -1;
	st->hw_rtcm_ephem = -1;
	st->hw_aic = -1;
	st->last_ack.cmd_id = -1;
}

/* ---- RTCM 3.x CRC-24Q (poly 0x1864CFB) ---- */
static uint32_t rtcm_crc24q(const uint8_t *buf, size_t len)
{
	uint32_t crc = 0;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)buf[i] << 16;
		for (int b = 0; b < 8; b++) {
			crc <<= 1;
			if (crc & 0x1000000u)
				crc ^= 0x1864cfbu;
		}
	}
	return crc & 0xffffffu;
}

static void handle_rtcm_frame(struct gnss_state *st, const uint8_t *frame, size_t total, uint64_t now_ms)
{
	if (total < 8)
		return;
	uint32_t calc = rtcm_crc24q(frame, total - 3);
	uint32_t got = ((uint32_t)frame[total - 3] << 16) |
		       ((uint32_t)frame[total - 2] << 8) |
		       (uint32_t)frame[total - 1];
	if (calc != got) {
		st->rtcm_bad_crc++;
		return;
	}
	uint16_t mtype = (uint16_t)(((uint16_t)frame[3] << 4) | ((frame[4] >> 4) & 0x0fu));

	st->rtcm_frames++;
	st->rtcm_bytes += total;
	st->dirty = 1;
	if (st->on_rtcm)
		st->on_rtcm(st->cb_ctx, frame, total);

	struct rtcm_stat *slot = NULL;
	for (int i = 0; i < GPSD_MAX_RTCM_TYPES; i++) {
		if (st->rtcm_types[i].used && st->rtcm_types[i].msg_type == mtype) {
			slot = &st->rtcm_types[i];
			break;
		}
		if (!st->rtcm_types[i].used && !slot)
			slot = &st->rtcm_types[i];
	}
	if (slot) {
		slot->used = 1;
		slot->msg_type = mtype;
		slot->count++;
		slot->last_len = (uint32_t)total;
		slot->last_ms = now_ms;
	}
}

/* ---- NMEA helpers ---- */
static int nmea_verify_checksum(const char *s, size_t *body_len_out)
{
	if (!s || s[0] != '$')
		return 0;
	const char *star = strchr(s + 1, '*');
	if (!star || !isxdigit((unsigned char)star[1]) || !isxdigit((unsigned char)star[2]))
		return 0;
	uint8_t x = 0;
	for (const char *p = s + 1; p < star; p++)
		x ^= (uint8_t)*p;
	char hex[3] = { star[1], star[2], 0 };
	unsigned long want = strtoul(hex, NULL, 16);
	if (x != (uint8_t)want)
		return 0;
	if (body_len_out)
		*body_len_out = (size_t)(star - (s + 1));
	return 1;
}

static int split_fields(char *buf, char *fields[], int max_f)
{
	int n = 0;
	char *p = buf;

	while (n < max_f) {
		fields[n++] = p;
		char *c = strchr(p, ',');
		if (!c)
			break;
		*c = '\0';
		p = c + 1;
	}
	return n;
}

static int parse_ddmm(const char *s, const char *hemi, double *out)
{
	if (!s || !*s || !hemi || !*hemi)
		return 0;
	double raw = strtod(s, NULL);
	int deg = (int)(raw / 100.0);
	double mins = raw - (double)deg * 100.0;
	double v = (double)deg + mins / 60.0;
	if (*hemi == 'S' || *hemi == 'W')
		v = -v;
	if (fabs(v) > 180.0)
		return 0;
	*out = v;
	return 1;
}

static void format_utc_time(const char *hhmmss, char *out, size_t cap)
{
	if (!hhmmss || strlen(hhmmss) < 6)
		return;
	if (hhmmss[6] == '.' && hhmmss[7])
		snprintf(out, cap, "%.2s:%.2s:%.2s.%s", hhmmss, hhmmss + 2, hhmmss + 4, hhmmss + 7);
	else
		snprintf(out, cap, "%.2s:%.2s:%.2s", hhmmss, hhmmss + 2, hhmmss + 4);
}

static void update_survey(struct gnss_state *st)
{
	if (!st->have_fix || (fabs(st->lat) < 1e-6 && fabs(st->lon) < 1e-6))
		return;
	double hd = (st->hdop > 0.2 && st->hdop < 50.0) ? st->hdop : 2.0;
	double w = 1.0 / (hd * hd);

	if (st->survey_count == 0) {
		st->survey_lat_min = st->survey_lat_max = st->lat;
		st->survey_lon_min = st->survey_lon_max = st->lon;
	} else {
		if (st->lat < st->survey_lat_min) st->survey_lat_min = st->lat;
		if (st->lat > st->survey_lat_max) st->survey_lat_max = st->lat;
		if (st->lon < st->survey_lon_min) st->survey_lon_min = st->lon;
		if (st->lon > st->survey_lon_max) st->survey_lon_max = st->lon;
	}
	st->survey_count++;
	st->survey_wsum += w;
	st->survey_lat_w += w * st->lat;
	st->survey_lon_w += w * st->lon;
	if (st->have_alt)
		st->survey_alt_w += w * st->alt_msl;
	st->survey_lat = st->survey_lat_w / st->survey_wsum;
	st->survey_lon = st->survey_lon_w / st->survey_wsum;
	st->survey_alt = st->survey_alt_w / st->survey_wsum;

	/* Relative (dN, dE) in meters from current running survey mean */
	double cos_lat = cos(st->survey_lat * (3.14159265358979323846 / 180.0));
	float dn = (float)((st->lat - st->survey_lat) * 111319.5);
	float de = (float)((st->lon - st->survey_lon) * 111319.5 * cos_lat);
	st->survey_pts[st->survey_pt_head].dn_m = dn;
	st->survey_pts[st->survey_pt_head].de_m = de;
	st->survey_pt_head = (st->survey_pt_head + 1) % GPSD_SURVEY_PTS;
	if (st->survey_pt_count < GPSD_SURVEY_PTS)
		st->survey_pt_count++;
}

static int talker_to_sysid(const char *t)
{
	if (!strcmp(t, "GP")) return 1;
	if (!strcmp(t, "GL")) return 2;
	if (!strcmp(t, "GA")) return 3;
	if (!strcmp(t, "GB") || !strcmp(t, "BD")) return 4;
	if (!strcmp(t, "GQ")) return 5;
	return 0;
}

static int is_sat_used(const struct gnss_state *st, const char *talker, int prn, uint64_t now_ms)
{
	int sid = talker_to_sysid(talker);
	for (int i = 0; i < 8; i++) {
		if (st->gsa[i].count <= 0) continue;
		if (now_ms > st->gsa[i].last_ms && now_ms - st->gsa[i].last_ms > 5000) continue;
		if (st->gsa[i].sys_id != 0 && sid != 0 && st->gsa[i].sys_id != sid) continue;
		for (int k = 0; k < st->gsa[i].count; k++) {
			if (st->gsa[i].prns[k] == prn)
				return 1;
		}
	}
	return 0;
}

static void refresh_sat_used_flags(struct gnss_state *st, uint64_t now_ms)
{
	for (int i = 0; i < GPSD_MAX_SATS; i++) {
		if (!st->sats[i].active) continue;
		st->sats[i].used = is_sat_used(st, st->sats[i].talker, st->sats[i].prn, now_ms);
	}
}

static void push_raw_tail(struct gnss_state *st, const char *line)
{
	snprintf(st->raw_tail[st->raw_tail_head], GPSD_RAW_LINE_MAX, "%s", line);
	st->raw_tail_head = (st->raw_tail_head + 1) % GPSD_RAW_TAIL;
	if (st->raw_tail_count < GPSD_RAW_TAIL)
		st->raw_tail_count++;
}

static void recompute_jam_stats(struct gnss_state *st)
{
	uint16_t vals[GPSD_JAM_BINS];
	int n = 0;
	uint16_t peak = 0;
	int peak_slot = -1;

	for (int i = 0; i < GPSD_JAM_BINS; i++) {
		uint16_t v = st->jam_bins[i];
		if (v == 0)
			continue;
		vals[n++] = v;
		if (v > peak) {
			peak = v;
			peak_slot = i;
		}
	}
	st->jam_bin_count = n;
	if (n == 0) {
		st->jam_floor = 0;
		st->jam_peak = 0;
		st->jam_peak_mhz = 0.0;
		st->jam_peak_db = 0.0;
		return;
	}
	/* Insertion sort for exact median noise floor */
	for (int i = 1; i < n; i++) {
		uint16_t key = vals[i];
		int j = i - 1;
		while (j >= 0 && vals[j] > key) {
			vals[j + 1] = vals[j];
			j--;
		}
		vals[j + 1] = key;
	}
	st->jam_floor = vals[n / 2];
	st->jam_peak = peak;
	if (st->jam_floor > 0 && peak > 0)
		st->jam_peak_db = 20.0 * log10((double)peak / (double)st->jam_floor);
	else
		st->jam_peak_db = 0.0;

	int total_sw = st->jam_sweeps_total > 0 ? st->jam_sweeps_total : 10;
	if (peak_slot >= 0 && st->jam_start_hz > 0 && st->jam_step_hz > 0) {
		double span_hz = (double)total_sw * (double)st->jam_step_hz;
		double fhz = (double)st->jam_start_hz +
			     (((double)peak_slot + 0.5) / (double)GPSD_JAM_BINS) * span_hz;
		st->jam_peak_mhz = fhz / 1e6;
	} else {
		st->jam_peak_mhz = 0.0;
	}
}

static void handle_pair(struct gnss_state *st, char *f[], int nf, uint64_t now_ms)
{
	st->cnt_pair++;
	if (!strcmp(f[0], "PAIR001") && nf >= 3) {
		int cid = atoi(f[1]);
		int res = atoi(f[2]);
		st->last_ack.cmd_id = cid;
		st->last_ack.result = res;
		st->last_ack.last_ms = now_ms;
		if (st->on_ack)
			st->on_ack(st->cb_ctx, cid, res);
	} else if (!strcmp(f[0], "PAIR021") && nf >= 4) {
		snprintf(st->fw_version, sizeof(st->fw_version), "%s", f[1]);
		snprintf(st->fw_band, sizeof(st->fw_band), "%s", f[2]);
		snprintf(st->fw_nav, sizeof(st->fw_nav), "%s", f[3]);
	} else if (!strcmp(f[0], "PAIR051") && nf >= 2) {
		st->hw_rate_ms = atoi(f[1]);
	} else if (!strcmp(f[0], "PAIR067") && nf >= 7) {
		for (int i = 0; i < 6; i++)
			st->constellations[i] = atoi(f[1 + i]);
		st->have_constellations = 1;
	} else if (!strcmp(f[0], "PAIR075") && nf >= 2) {
		st->hw_aic = atoi(f[1]);
	} else if (!strcmp(f[0], "PAIR401") && nf >= 2) {
		st->hw_dgps = atoi(f[1]);
	} else if (!strcmp(f[0], "PAIR411") && nf >= 2) {
		st->hw_sbas = atoi(f[1]);
	} else if (!strcmp(f[0], "PAIR433") && nf >= 2) {
		st->hw_rtcm_mode = atoi(f[1]);
	} else if (!strcmp(f[0], "PAIR435") && nf >= 2) {
		st->hw_rtcm_1005 = atoi(f[1]);
	} else if (!strcmp(f[0], "PAIR437") && nf >= 2) {
		st->hw_rtcm_ephem = atoi(f[1]);
	} else if (!strcmp(f[0], "PAIR865") && nf >= 2) {
		st->hw_baud = atoi(f[1]);
	} else if (!strcmp(f[0], "PAIREPE") && nf >= 3) {
		st->cnt_epe++;
		if (*f[1] && *f[2]) {
			st->epe_h = strtod(f[1], NULL);
			st->epe_v = strtod(f[2], NULL);
			st->have_epe = 1;
		}
	} else if (!strcmp(f[0], "PAIRAGC") && nf >= 9) {
		st->agc_tick = (uint32_t)strtoul(f[1], NULL, 10);
		int sum = 0;
		for (int i = 0; i < 4; i++) {
			st->agc_adc[i] = atoi(f[2 + i]);
			sum += st->agc_adc[i];
		}
		st->agc_lna = (int)strtol(f[6], NULL, 16);
		st->agc_pga = (int)strtol(f[7], NULL, 16);
		st->agc_lock = (int)strtol(f[8], NULL, 16);
		st->agc_valid = 1;
		st->agc_last_ms = now_ms;
		int avg = sum / 4;
		if (avg < 0) avg = 0;
		if (avg > 65535) avg = 65535;
		st->agc_hist[st->agc_hist_head] = (uint16_t)avg;
		st->agc_hist_head = (st->agc_hist_head + 1) % GPSD_AGC_HIST;
		if (st->agc_hist_count < GPSD_AGC_HIST)
			st->agc_hist_count++;
	} else if (!strcmp(f[0], "PAIRJAM") && nf >= 2) {
		int kind = atoi(f[1]);
		if (kind == 1 && nf >= 8) {
			/* $PAIRJAM,1,<count>,<start_hz>,<num_sweeps>,<step_hz>,<bw_hz>,<band> */
			st->jam_start_hz = strtoull(f[3], NULL, 10);
			st->jam_sweeps_total = atoi(f[4]);
			if (st->jam_sweeps_total < 1)
				st->jam_sweeps_total = 10;
			else if (st->jam_sweeps_total > 100)
				st->jam_sweeps_total = 100;
			st->jam_step_hz = (uint32_t)strtoul(f[5], NULL, 10);
			st->jam_bw_hz = (uint32_t)strtoul(f[6], NULL, 10);
			if (st->jam_start_hz > 0) {
				if (st->jam_start_hz < 1568000000ULL)
					st->jam_band = 2; /* BeiDou B1I */
				else if (st->jam_start_hz < 1590000000ULL)
					st->jam_band = 0; /* GPS L1 */
				else
					st->jam_band = 1; /* GLONASS G1 */
			}
			memset(st->jam_bins, 0, sizeof(st->jam_bins));
			st->jam_bin_count = 0;
			st->jam_sweeps_done = 0;
			st->jam_floor = 0;
			st->jam_peak = 0;
			st->jam_peak_mhz = 0.0;
			st->jam_peak_db = 0.0;
			st->jam_scanning = 1;
			st->jam_err = 0;
			st->jam_req_ms = now_ms;
		} else if (kind == 2 && nf >= 4) {
			/* $PAIRJAM,2,<seq>,<b0>,<b1>,... (5 chunks/sweep, 231 bins/sweep) */
			static const int chunk_offs[5] = { 0, 49, 98, 147, 195 };
			if (!st->jam_scanning)
				return;
			int seq = atoi(f[2]);
			if (seq >= 1) {
				int sweep = (seq - 1) / 10;
				int chunk = (seq - 1) % 10;
				int total_sw = st->jam_sweeps_total > 0 ? st->jam_sweeps_total : 10;
				if (sweep >= total_sw) {
					/* Firmware keeps sweeping past total_sw in mode 2; stop cleanly */
					st->jam_sweeps_done = total_sw;
					st->jam_scanning = 0;
					st->jam_err = 0;
					st->jam_last_ms = now_ms;
					recompute_jam_stats(st);
					if (st->on_jam_done)
						st->on_jam_done(st->cb_ctx);
				} else if (chunk >= 0 && chunk < 5) {
					int base = sweep * 231 + chunk_offs[chunk];
					int total_raw = total_sw * 231;
					for (int k = 3; k < nf; k++) {
						int v = atoi(f[k]);
						if (v < 1) v = 1;
						if (v > 65535) v = 65535;
						int raw_idx = base + (k - 3);
						int slot = (int)(((uint64_t)raw_idx * GPSD_JAM_BINS) /
								 (uint64_t)total_raw);
						if (slot >= 0 && slot < GPSD_JAM_BINS &&
						    (uint16_t)v > st->jam_bins[slot]) {
							st->jam_bins[slot] = (uint16_t)v;
						}
					}
					if (sweep + 1 > st->jam_sweeps_done)
						st->jam_sweeps_done = sweep + 1;
					st->jam_req_ms = now_ms;
					st->jam_last_ms = now_ms;
					recompute_jam_stats(st);
					if (sweep == total_sw - 1 && chunk == 4) {
						st->jam_scanning = 0;
						st->jam_err = 0;
						if (st->on_jam_done)
							st->on_jam_done(st->cb_ctx);
					}
				}
			}
		} else if (kind == 0) {
			st->jam_scanning = 0;
			st->jam_err = 0;
			st->jam_last_ms = now_ms;
			recompute_jam_stats(st);
		} else if (kind == 4) {
			st->jam_scanning = 0;
			st->jam_err = 1;
		}
	}
	st->dirty = 1;
}

static void handle_nmea_line(struct gnss_state *st, const char *line, uint64_t now_ms)
{
	/* Ignore Airoha binary 0x232b ($+#) packets interleaved during $PAIR392 jam scans */
	if (line[0] == '$' && line[1] == '+' && line[2] == '#')
		return;
	size_t blen = 0;
	if (!nmea_verify_checksum(line, &blen)) {
		if (!st->jam_scanning)
			st->nmea_bad_csum++;
		return;
	}
	st->nmea_sentences++;
	if (strncmp(line, "$PAIRJAM,2,", 11) != 0 && strncmp(line, "$PAIRJAM,3,", 11) != 0)
		push_raw_tail(st, line);
	if (st->on_nmea &&
	    strncmp(line, "$PAIRAGC", 8) != 0 &&
	    strncmp(line, "$PAIRJAM", 8) != 0)
		st->on_nmea(st->cb_ctx, line, strlen(line));

	char copy[512];
	if (blen >= sizeof(copy))
		blen = sizeof(copy) - 1;
	memcpy(copy, line + 1, blen);
	copy[blen] = '\0';

	char *f[64];
	int nf = split_fields(copy, f, 64);
	if (nf < 1)
		return;

	if (strncmp(f[0], "PAIR", 4) == 0) {
		handle_pair(st, f, nf, now_ms);
		return;
	}
	if (strlen(f[0]) < 5)
		return;

	const char *talker = f[0];
	const char *kind = f[0] + 2;

	if (!strcmp(kind, "GGA") && nf >= 12) {
		st->cnt_gga++;
		format_utc_time(f[1], st->utc_time, sizeof(st->utc_time));
		st->fix_quality = *f[6] ? atoi(f[6]) : 0;
		st->sats_used_gga = *f[7] ? atoi(f[7]) : 0;
		if (*f[8]) st->hdop = strtod(f[8], NULL);
		if (*f[9]) { st->alt_msl = strtod(f[9], NULL); st->have_alt = 1; }
		if (*f[11]) { st->geoid_sep = strtod(f[11], NULL); st->have_geoid = 1; }
		double lat = 0, lon = 0;
		if (st->fix_quality >= 1 && st->fix_quality <= 5 &&
		    parse_ddmm(f[2], f[3], &lat) && parse_ddmm(f[4], f[5], &lon)) {
			st->lat = lat;
			st->lon = lon;
			st->have_fix = 1;
			st->last_fix_ms = now_ms;
			update_survey(st);
		} else if (st->fix_quality == 0) {
			st->have_fix = 0;
		}
		st->dirty = 1;
	} else if (!strcmp(kind, "RMC") && nf >= 10) {
		st->cnt_rmc++;
		format_utc_time(f[1], st->utc_time, sizeof(st->utc_time));
		st->rmc_valid = (f[2][0] == 'A');
		double lat = 0, lon = 0;
		if (st->rmc_valid && parse_ddmm(f[3], f[4], &lat) && parse_ddmm(f[5], f[6], &lon)) {
			st->lat = lat;
			st->lon = lon;
			st->have_fix = 1;
			st->last_fix_ms = now_ms;
		}
		if (*f[7]) {
			st->speed_knots = strtod(f[7], NULL);
			st->speed_kmh = st->speed_knots * 1.852;
			st->speed_ms = st->speed_knots * 0.514444;
		}
		if (*f[8]) {
			st->course_true = strtod(f[8], NULL);
			st->have_course = 1;
		}
		if (strlen(f[9]) == 6) {
			int dd = (f[9][0] - '0') * 10 + (f[9][1] - '0');
			int mm = (f[9][2] - '0') * 10 + (f[9][3] - '0');
			int yy = 2000 + (f[9][4] - '0') * 10 + (f[9][5] - '0');
			if (yy >= 2024 && mm >= 1 && mm <= 12 && dd >= 1 && dd <= 31) {
				snprintf(st->utc_date, sizeof(st->utc_date), "%04d-%02d-%02d", yy, mm, dd);
				if (strlen(f[1]) >= 6) {
					struct tm tm;
					memset(&tm, 0, sizeof(tm));
					tm.tm_year = yy - 1900;
					tm.tm_mon = mm - 1;
					tm.tm_mday = dd;
					tm.tm_hour = (f[1][0] - '0') * 10 + (f[1][1] - '0');
					tm.tm_min = (f[1][2] - '0') * 10 + (f[1][3] - '0');
					tm.tm_sec = (f[1][4] - '0') * 10 + (f[1][5] - '0');
					time_t sec = timegm(&tm);
					int ms = 0;
					if (f[1][6] == '.' && f[1][7])
						ms = (int)llround(strtod(f[1] + 6, NULL) * 1000.0);
					if (sec > 1704067200) {
						st->utc_epoch_ms = (int64_t)sec * 1000ll + ms;
						struct timespec sys_ts;
						clock_gettime(CLOCK_REALTIME, &sys_ts);
						int64_t sys_ms = (int64_t)sys_ts.tv_sec * 1000ll + sys_ts.tv_nsec / 1000000ll;
						st->clock_off_ms = sys_ms - st->utc_epoch_ms;
						st->have_clock_off = 1;
					}
				}
			}
		}
		st->dirty = 1;
	} else if (!strcmp(kind, "GSA") && nf >= 18) {
		st->cnt_gsa++;
		int dims = *f[2] ? atoi(f[2]) : 1;
		if (dims >= 1 && dims <= 3)
			st->fix_dims = dims;
		if (*f[15]) st->pdop = strtod(f[15], NULL);
		if (*f[16]) st->hdop = strtod(f[16], NULL);
		if (*f[17]) st->vdop = strtod(f[17], NULL);
		int sys_id = (nf >= 19 && *f[18]) ? atoi(f[18]) : talker_to_sysid(talker);
		if (sys_id >= 0 && sys_id < 8) {
			st->gsa[sys_id].sys_id = sys_id;
			st->gsa[sys_id].count = 0;
			st->gsa[sys_id].last_ms = now_ms;
			for (int k = 3; k <= 14; k++) {
				if (*f[k]) {
					int prn = atoi(f[k]);
					if (prn > 0)
						st->gsa[sys_id].prns[st->gsa[sys_id].count++] = prn;
				}
			}
			refresh_sat_used_flags(st, now_ms);
		}
		st->dirty = 1;
	} else if (!strcmp(kind, "GSV") && nf >= 4) {
		st->cnt_gsv++;
		int total_msgs = atoi(f[1]);
		int msg_nr = atoi(f[2]);
		int total_sats = atoi(f[3]);
		if (total_msgs < 1 || msg_nr < 1 || msg_nr > total_msgs)
			return;
		int rem = total_sats - (msg_nr - 1) * 4;
		if (rem < 0) rem = 0;
		if (rem > 4) rem = 4;
		/* NMEA 4.11 trailing signal ID sits after the `rem` 4-field sat tuples */
		int sig_idx = 4 + rem * 4;
		int sig_id = (nf > sig_idx && *f[sig_idx]) ? atoi(f[sig_idx]) : 0;
		char tk[3] = { talker[0], talker[1], '\0' };

		for (int i = 0; i < rem; i++) {
			int base = 4 + i * 4;
			if (base + 3 >= nf || !*f[base])
				continue;
			int prn = atoi(f[base]);
			if (prn <= 0)
				continue;
			int elev = *f[base + 1] ? atoi(f[base + 1]) : -1;
			int azim = *f[base + 2] ? atoi(f[base + 2]) : -1;
			int snr = *f[base + 3] ? atoi(f[base + 3]) : -1;

			struct sat_info *slot = NULL;
			for (int s = 0; s < GPSD_MAX_SATS; s++) {
				if (st->sats[s].active &&
				    st->sats[s].prn == prn &&
				    st->sats[s].sig_id == sig_id &&
				    strcmp(st->sats[s].talker, tk) == 0) {
					slot = &st->sats[s];
					break;
				}
				if (!st->sats[s].active && !slot)
					slot = &st->sats[s];
			}
			if (slot) {
				slot->active = 1;
				memcpy(slot->talker, tk, 3);
				slot->prn = prn;
				slot->sig_id = sig_id;
				slot->elev = elev;
				slot->azim = azim;
				slot->snr = snr;
				slot->used = is_sat_used(st, tk, prn, now_ms);
				slot->last_ms = now_ms;
			}
		}
		st->dirty = 1;
	} else if (!strcmp(kind, "GST") && nf >= 9) {
		st->cnt_gst++;
		if (*f[2]) st->gst_rms = strtod(f[2], NULL);
		if (*f[3]) st->gst_maj = strtod(f[3], NULL);
		if (*f[4]) st->gst_min = strtod(f[4], NULL);
		if (*f[5]) st->gst_orient = strtod(f[5], NULL);
		if (*f[6] && *f[7]) {
			st->gst_lat_sd = strtod(f[6], NULL);
			st->gst_lon_sd = strtod(f[7], NULL);
			st->gst_alt_sd = *f[8] ? strtod(f[8], NULL) : 0.0;
			st->have_gst = 1;
		}
		st->dirty = 1;
	} else if (!strcmp(kind, "VTG") && nf >= 8) {
		st->cnt_vtg++;
		if (*f[1]) { st->course_true = strtod(f[1], NULL); st->have_course = 1; }
		if (*f[3]) st->course_mag = strtod(f[3], NULL);
		if (*f[5]) st->speed_knots = strtod(f[5], NULL);
		if (*f[7]) { st->speed_kmh = strtod(f[7], NULL); st->speed_ms = st->speed_kmh / 3.6; }
	} else if (!strcmp(kind, "ZDA") && nf >= 5) {
		st->cnt_zda++;
		format_utc_time(f[1], st->utc_time, sizeof(st->utc_time));
		if (*f[2] && *f[3] && *f[4]) {
			int yy = atoi(f[4]), mo = atoi(f[3]), da = atoi(f[2]);
			if (yy >= 2024 && yy <= 2099 && mo >= 1 && mo <= 12 && da >= 1 && da <= 31)
				snprintf(st->utc_date, sizeof(st->utc_date), "%04d-%02d-%02d",
					 yy, mo, da);
		}
	} else if (!strcmp(kind, "GLL")) {
		st->cnt_gll++;
	} else if (!strcmp(kind, "EPE") && nf >= 3) {
		st->cnt_epe++;
		if (*f[1] && *f[2]) {
			st->epe_h = strtod(f[1], NULL);
			st->epe_v = strtod(f[2], NULL);
			st->have_epe = 1;
		}
	}
}

void gnss_feed(struct gnss_state *st, const uint8_t *data, size_t len, uint64_t now_ms)
{
	st->last_rx_ms = now_ms;
	for (size_t i = 0; i < len; i++) {
		uint8_t b = data[i];

		if (st->in_rtcm) {
			st->rtcm_buf[st->rtcm_len++] = b;
			if (st->rtcm_len == 3) {
				if ((st->rtcm_buf[1] & 0xfcu) != 0) {
					/* False 0xD3 sync, abort RTCM frame */
					st->in_rtcm = 0;
					st->rtcm_len = 0;
					continue;
				}
				size_t plen = ((size_t)(st->rtcm_buf[1] & 0x03u) << 8) | st->rtcm_buf[2];
				st->rtcm_want = 3 + plen + 3;
				if (st->rtcm_want > sizeof(st->rtcm_buf) || plen < 2) {
					st->in_rtcm = 0;
					st->rtcm_len = 0;
				}
			} else if (st->rtcm_len >= 3 && st->rtcm_len >= st->rtcm_want) {
				handle_rtcm_frame(st, st->rtcm_buf, st->rtcm_len, now_ms);
				st->in_rtcm = 0;
				st->rtcm_len = 0;
			}
			continue;
		}

		if (b == 0xd3u && !st->nmea_active && !st->jam_scanning) {
			st->in_rtcm = 1;
			st->rtcm_buf[0] = b;
			st->rtcm_len = 1;
			st->rtcm_want = 0;
			continue;
		}

		if (b == '$') {
			st->nmea_active = 1;
			st->nmea_len = 0;
			st->nmea_buf[st->nmea_len++] = '$';
		} else if (st->nmea_active) {
			if (b == '\r' || b == '\n') {
				st->nmea_buf[st->nmea_len] = '\0';
				if (st->nmea_len >= 6)
					handle_nmea_line(st, st->nmea_buf, now_ms);
				st->nmea_active = 0;
				st->nmea_len = 0;
			} else if (st->nmea_len + 1 < sizeof(st->nmea_buf)) {
				st->nmea_buf[st->nmea_len++] = (char)b;
			} else {
				st->nmea_active = 0;
				st->nmea_len = 0;
				if (!st->jam_scanning)
					st->nmea_bad_csum++;
			}
		}
	}
}

void gnss_prune_sats(struct gnss_state *st, uint64_t now_ms)
{
	for (int i = 0; i < GPSD_MAX_SATS; i++) {
		if (st->sats[i].active && now_ms > st->sats[i].last_ms && now_ms - st->sats[i].last_ms > 6000) {
			st->sats[i].active = 0;
			st->dirty = 1;
		}
	}
}
