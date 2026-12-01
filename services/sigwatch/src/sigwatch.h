// SPDX-License-Identifier: MIT
#ifndef W1700K_SIGWATCH_H
#define W1700K_SIGWATCH_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SW_MAX_RULES 192
#define SW_MAX_ALLOW 128
#define SW_MAX_SIGHTINGS 1024
#define SW_HASH_SZ 2048
#define SW_MAX_ALERTS 256
#define SW_MAX_UUID16 12
#define SW_MAX_UUID128 4
#define SW_MAX_PROBE_TRACK 128
#define SW_MAX_SPAM_MACS 64
#define SW_MAX_DFS_EVENTS 128
#define SW_DFS_PRI_WIN 32

enum sw_band {
	SW_BAND_2G = 0,
	SW_BAND_5G = 1,
	SW_BAND_6G = 2,
	SW_BAND_BLE = 3,
	SW_BAND_DFS = 4,
};

enum sw_tier {
	SW_TIER_LOW = 0,
	SW_TIER_MEDIUM = 1,
	SW_TIER_HIGH = 2,
};

enum sw_cat {
	SW_CAT_NONE = 0,
	SW_CAT_ALPR = 1,
	SW_CAT_LE_GEAR = 2,
	SW_CAT_GLASSES_CAM = 3,
	SW_CAT_TRACKER = 4,
	SW_CAT_DRONE_RID = 5,
	SW_CAT_SKIMMER = 6,
	SW_CAT_RF_ATTACK = 7,
	SW_CAT_WATCHLIST = 8,
	SW_CAT_DFS_RADAR = 9,
	SW_CAT_COUNT = 10,
};

enum sw_threat_level {
	SW_THREAT_CLEAR = 0,
	SW_THREAT_CAUTION = 1,
	SW_THREAT_ALERT = 2,
};

/* Match type flags for rules */
enum sw_match_kind {
	SW_MATCH_OUI = 1,		/* 3-byte OUI prefix (Wi-Fi or BLE) */
	SW_MATCH_MAC = 2,		/* exact 6-byte MAC */
	SW_MATCH_SSID_PREFIX = 3,	/* case-insensitive Wi-Fi SSID prefix */
	SW_MATCH_SSID_SUB = 4,		/* case-insensitive Wi-Fi SSID substring */
	SW_MATCH_BLE_NAME_SUB = 5,	/* case-insensitive BLE local name substring */
	SW_MATCH_BLE_UUID16 = 6,	/* 16-bit BLE Service UUID or Service Data UUID */
	SW_MATCH_BLE_UUID128 = 7,	/* 128-bit BLE Service UUID (standard byte order) */
	SW_MATCH_BLE_COMPANY = 8,	/* 16-bit BLE SIG Manufacturer Company ID */
};

struct sw_rule {
	char id[40];
	char name[64];
	enum sw_cat cat;
	enum sw_tier tier;
	int weight;
	enum sw_match_kind kind;
	uint8_t bytes[16];		/* OUI(3), MAC(6), or UUID128(16) */
	uint16_t u16;			/* UUID16 or Company ID */
	char text[48];			/* SSID or BLE name pattern */
	int custom;			/* 1 = user-added/runtime rule */
	int enabled;
};

struct sw_allow_entry {
	int is_mac;			/* 1 = MAC/OUI prefix, 0 = SSID/name substring */
	uint8_t mac[6];
	int mac_len;			/* 3 for OUI, 6 for exact MAC */
	char text[48];
	char note[48];
};

struct sw_gps {
	int valid;
	double lat;
	double lon;
	double alt_m;
};

struct sw_remote_id {
	int valid;
	uint8_t ua_type;
	uint8_t id_type;
	char uas_id[24];
	char operator_id[24];
	int has_loc;
	double lat, lon;
	float alt_m;
	float speed_ms;
	float heading_deg;
	int has_pilot;
	double pilot_lat, pilot_lon;
	char transport[12];		/* "BLE", "Beacon", "NAN" */
};

/* Decoded 802.11 management frame passed from wifi_ingest -> engine */
struct sw_wifi_frame {
	uint64_t ts_ms;
	enum sw_band band;
	uint16_t freq_mhz;
	uint8_t channel;
	int8_t rssi_dbm;
	uint8_t subtype;		/* 802.11 mgmt subtype: 0x04 probe req, 0x05 resp, 0x08 beacon, 0x0a disassoc, 0x0c deauth, 0x0d action */
	uint8_t sa[6];			/* source address */
	uint8_t bssid[6];
	char ssid[36];
	int ssid_len;			/* -1 if no SSID IE present, 0 if wildcard/empty */
	struct sw_gps gps;
	struct sw_remote_id rid;
};

/* Decoded passive BLE advertisement report passed from ble_ingest -> engine */
struct sw_ble_adv {
	uint64_t ts_ms;
	uint8_t mac[6];
	uint8_t addr_type;		/* 0=public, 1=random */
	uint8_t event_flags;
	int8_t rssi_dbm;
	uint8_t channel;		/* 37, 38, 39 */
	char name[36];
	uint16_t uuid16[SW_MAX_UUID16];
	int n_uuid16;
	uint8_t uuid128[SW_MAX_UUID128][16];
	int n_uuid128;
	int has_company;
	uint16_t company_id;
	uint8_t mfg_data[32];
	int mfg_len;
	int has_svc_data16;
	uint16_t svc_data_uuid16;
	uint8_t svc_data[32];
	int svc_data_len;
	int dult_separated;		/* Apple Find My / DULT unwanted-tracker separated bit */
	int ble_spam_candidate;		/* AppleJuice / FastPair / SwiftPair rapid random-MAC spam pattern */
	struct sw_remote_id rid;
};

/* Decoded Band-0 WF4 DFS / RDD pulse descriptor passed from dfs_ingest -> engine */
struct sw_dfs_pulse {
	uint64_t ts_ms;			/* monotonic ms */
	uint64_t wall_ms;		/* wall-clock ms */
	uint32_t seq;			/* hardware/WM sequence */
	uint32_t w0;			/* raw RDD word 0 */
	uint32_t w1;			/* raw RDD word 1 */
	uint32_t ts_ticks;		/* 26-bit 2.5 MHz (0.4 us/tick) hardware timestamp */
	uint16_t freq_mhz;		/* WF4 centre frequency MHz */
	uint8_t channel;		/* derived 5 GHz / 2.4 GHz channel */
	uint8_t width_raw;		/* w1[5:0] width/extension field */
	uint8_t power_raw;		/* w0[31:24] pulse power field */
	int8_t rssi_dbm;		/* B0_C4 CSD RSSI dBm */
	uint8_t is_test_pulse;		/* 1 if 0xccccdddd / 0xaaaabbbb */
	uint8_t is_5g;			/* 1 if >= 4000 MHz */
};

/* Stored DFS / RDD event in engine ring buffer (for GET /api/dfs) */
struct sw_dfs_event {
	uint64_t seq;
	uint64_t ts_ms;			/* wall-clock ms */
	uint16_t freq_mhz;
	uint8_t channel;
	int8_t rssi_dbm;
	uint32_t w0;
	uint32_t w1;
	uint32_t pri_us;		/* detected PRI in us (0 if single pulse) */
	uint8_t width_raw;
	uint8_t power_raw;
	uint8_t pulse_count;		/* matched pulses in radar burst (1 for raw pulse) */
	uint8_t is_radar;		/* 1 = classified radar burst */
	uint8_t is_test;		/* 1 = hardware self-test pulse */
	char kind[32];			/* "PULSE", "HW_TEST_PULSE", "FCC Type 0 (1428 us)", ... */
};

struct sw_dfs_hist_entry {
	uint64_t ts_ms;
	uint32_t ts_ticks;
	uint16_t freq_mhz;
	uint8_t width_raw;
};

struct sw_sighting {
	int used;
	uint8_t mac[6];
	int is_ble;
	uint8_t addr_type;
	enum sw_band band;
	uint16_t freq_mhz;
	uint8_t channel;
	int8_t rssi_dbm;
	int8_t rssi_max;
	uint64_t first_seen_ms;
	uint64_t last_seen_ms;
	uint64_t last_scored_ms;
	uint32_t hits;
	char label[40];			/* SSID or BLE local name */
	char rule_id[40];
	char rule_name[64];
	enum sw_cat cat;
	enum sw_tier tier;
	int weight;
	int allowlisted;
	int persistent;			/* tracker seen across >= 180s */
	struct sw_gps gps;
	struct sw_remote_id rid;
};

struct sw_alert {
	uint64_t seq;
	uint64_t ts_ms;
	uint8_t mac[6];
	int is_ble;
	enum sw_band band;
	uint16_t freq_mhz;
	int8_t rssi_dbm;
	enum sw_cat cat;
	enum sw_tier tier;
	int weight;
	int score_after;
	char rule_id[40];
	char rule_name[64];
	char detail[128];
	struct sw_gps gps;
};

struct sw_probe_state {
	int used;
	uint8_t mac[6];
	uint64_t window_start_ms;
	uint64_t last_ms;
	uint32_t chan_mask;
	int wildcard_count;
	int ascending_steps;
	int sweep_cycles;
	uint8_t last_ch;
	uint64_t last_alert_ms;
};

struct sw_engine_stats {
	uint64_t wifi_frames;
	uint64_t wifi_2g;
	uint64_t wifi_5g;
	uint64_t wifi_6g;
	uint64_t ble_advs;
	uint64_t total_matches;
	uint64_t total_alerts;
	uint64_t spam_suppressed;
	uint64_t deauth_frames;
	uint64_t rid_decoded;
	uint64_t dfs_pulses;
	uint64_t dfs_radar_events;
	uint64_t dfs_test_pulses;
	uint64_t cat_hits[SW_CAT_COUNT];
	int threat_score;
	enum sw_threat_level threat_level;
	int active_sightings;
	int matched_sightings;
};

struct sw_sb {
	char *buf;
	size_t cap;
	size_t len;
	int truncated;
};

struct sw_engine {
	pthread_mutex_t lock;
	struct sw_rule rules[SW_MAX_RULES];
	int n_rules;
	struct sw_allow_entry allow[SW_MAX_ALLOW];
	int n_allow;
	struct sw_sighting sightings[SW_MAX_SIGHTINGS];
	int16_t hash_slot[SW_HASH_SZ];	/* open-addressing index into sightings[], -1=empty */
	int n_sightings_used;

	/* Pre-indexed rule fast paths (rebuilt whenever rules change) */
	uint64_t oui_b0_mask[4];	/* 256-bit bloom for OUI/MAC first byte */
	uint64_t uuid16_mask[16];	/* 1024-bit hash bloom for BLE UUID16 */
	uint64_t cid_mask[16];		/* 1024-bit hash bloom for BLE Company ID */
	uint16_t idx_oui_mac[SW_MAX_RULES];
	int n_oui_mac;
	uint16_t idx_ssid[SW_MAX_RULES];
	int n_ssid;
	uint16_t idx_ble_name[SW_MAX_RULES];
	int n_ble_name;
	uint16_t idx_ble_u16[SW_MAX_RULES];
	int n_ble_u16;
	uint16_t idx_ble_u128[SW_MAX_RULES];
	int n_ble_u128;
	uint16_t idx_ble_cid[SW_MAX_RULES];
	int n_ble_cid;

	struct sw_alert alerts[SW_MAX_ALERTS];
	uint64_t alert_seq;
	int alert_head;
	int alert_count;

	/* Eye Spy decaying threat score */
	int threat_score;
	uint64_t last_decay_ms;

	/* Behavioral windows */
	struct sw_probe_state probes[SW_MAX_PROBE_TRACK];
	uint64_t deauth_win_ms;
	int deauth_win_cnt;
	uint64_t deauth_last_alert_ms;
	uint64_t spam_win_ms;
	int spam_win_cnt;
	uint8_t spam_macs[SW_MAX_SPAM_MACS][6];
	int spam_mac_cnt;
	uint64_t spam_last_alert_ms;

	/* Last known GPS fix from Wi-Fi PPI/Kismet tags */
	struct sw_gps last_gps;
	uint64_t last_gps_ms;

	/* Counters */
	struct sw_engine_stats st;

	/* Persistent custom rules file (optional) */
	char rules_path[256];

	/* Live ingestion connection states (atomics updated by ingest threads) */
	atomic_int wifi_connected;
	atomic_int ble_connected;
	char ble_version[48];

	/* Band-0 WF4 DFS / RDD background radar monitor state */
	atomic_int dfs_connected;
	atomic_int dfs_freq_mhz;
	atomic_int dfs_target_freq_mhz;		/* 0=auto 5G DFS sweep, else fixed MHz */
	atomic_int dfs_rssi_dbm;
	atomic_uint dfs_hops;
	atomic_int dfs_req_freq;		/* >=0 pending tune request, -1 none */
	atomic_int dfs_req_test_pulse;		/* 1 = pending one-shot HW test pulse */
	struct sw_dfs_event dfs_events[SW_MAX_DFS_EVENTS];
	uint64_t dfs_event_seq;
	int dfs_head;
	int dfs_count;
	struct sw_dfs_hist_entry dfs_hist[SW_DFS_PRI_WIN];
	int dfs_hist_head;
	int dfs_hist_count;
	uint64_t dfs_last_radar_ms;
	uint16_t dfs_last_radar_freq;
};

/* Helpers */
uint64_t sw_now_ms(void);
uint64_t sw_wall_ms(void);
const char *sw_cat_name(enum sw_cat c);
enum sw_cat sw_cat_parse(const char *s);
const char *sw_tier_name(enum sw_tier t);
enum sw_tier sw_tier_parse(const char *s);
const char *sw_band_name(enum sw_band b);
const char *sw_threat_name(enum sw_threat_level lvl);
void sw_mac_str(const uint8_t mac[6], char out[18]);
int sw_parse_hex_bytes(const char *s, uint8_t *out, int max_bytes);

void sw_sb_init(struct sw_sb *sb, char *buf, size_t cap);
void sw_sb_puts(struct sw_sb *sb, const char *s);
void sw_sb_printf(struct sw_sb *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sw_sb_put_json_str(struct sw_sb *sb, const char *s);

/* Engine (engine.c) */
void sw_engine_init(struct sw_engine *e, const char *rules_path);
void sw_engine_destroy(struct sw_engine *e);
void sw_engine_tick(struct sw_engine *e, uint64_t now_ms);
void sw_engine_on_wifi(struct sw_engine *e, const struct sw_wifi_frame *f);
void sw_engine_on_ble(struct sw_engine *e, const struct sw_ble_adv *a);
void sw_engine_on_dfs(struct sw_engine *e, const struct sw_dfs_pulse *p);
void sw_engine_clear(struct sw_engine *e);
int sw_engine_load_rules_file(struct sw_engine *e, const char *path);
int sw_engine_save_custom_rules(struct sw_engine *e);
int sw_engine_add_custom_rule(struct sw_engine *e, const struct sw_rule *r);
int sw_engine_del_custom_rule(struct sw_engine *e, const char *id);
int sw_engine_add_allow(struct sw_engine *e, const struct sw_allow_entry *a);
int sw_engine_del_allow(struct sw_engine *e, int idx);

/* JSON serialization (engine.c) */
void sw_json_status(struct sw_engine *e, struct sw_sb *sb, const char *listen_str,
		    const char *wifi_src, const char *ble_dev, const char *dfs_dev, int sse_clients);
void sw_json_sightings(struct sw_engine *e, struct sw_sb *sb, int matches_only);
void sw_json_alerts(struct sw_engine *e, struct sw_sb *sb, uint64_t since_seq);
void sw_json_rules(struct sw_engine *e, struct sw_sb *sb);
void sw_json_dfs(struct sw_engine *e, struct sw_sb *sb, uint64_t since_seq);

/* ASTM F3411 / OpenDroneID decoder (rid.c) */
int sw_rid_parse_msg(const uint8_t *msg, size_t len, struct sw_remote_id *out, const char *transport);
int sw_rid_parse_ble_svc(const uint8_t *data, size_t len, struct sw_remote_id *out);
int sw_rid_parse_wifi_ie(const uint8_t *ie_val, size_t len, struct sw_remote_id *out, const char *transport);

/* Wi-Fi PCAPng / PCAP ingest (wifi_ingest.c) */
struct sw_wifi_parser {
	uint8_t *buf;
	size_t len;
	size_t cap;
	int format;			/* 0=unknown, 1=pcapng, 2=pcap */
	uint32_t linktype;		/* 192=PPI, 127=Radiotap, 105=raw 802.11 */
};

void sw_wifi_parser_init(struct sw_wifi_parser *p);
void sw_wifi_parser_free(struct sw_wifi_parser *p);
void sw_wifi_parser_feed(struct sw_wifi_parser *p, struct sw_engine *e, const uint8_t *data, size_t n);
int sw_wifi_parse_packet(const uint8_t *pkt, size_t len, uint32_t linktype,
			 const struct sw_gps *opt_gps, uint64_t ts_ms, struct sw_wifi_frame *out);

struct sw_wifi_thread {
	struct sw_engine *engine;
	char host[64];
	int port;
	atomic_int *stopping;
	pthread_t tid;
	int started;
};

int sw_wifi_start(struct sw_wifi_thread *wt, struct sw_engine *e, const char *host, int port, atomic_int *stopping);
void sw_wifi_stop(struct sw_wifi_thread *wt);

/* Passive BLE EFR32MG21 BGAPI ingest (ble_ingest.c) */
int sw_ble_parse_bgapi_evt(uint8_t cls, uint8_t id, const uint8_t *body, size_t len,
			   uint64_t ts_ms, struct sw_ble_adv *out);

struct sw_ble_thread {
	struct sw_engine *engine;
	char dev[128];
	int baud;
	atomic_int *stopping;
	pthread_t tid;
	int started;
};

int sw_ble_start(struct sw_ble_thread *bt, struct sw_engine *e, const char *dev, int baud, atomic_int *stopping);
void sw_ble_stop(struct sw_ble_thread *bt);

/* Band-0 WF4 DFS / RDD background radar ingest (dfs_ingest.c) */
int sw_dfs_decode_raw(uint32_t w0, uint32_t w1, uint32_t meta, uint32_t seq,
		      uint64_t ts_ms, uint64_t wall_ms, struct sw_dfs_pulse *out);

struct sw_dfs_thread {
	struct sw_engine *engine;
	char dev[128];
	int freq_mhz;			/* 0=auto 5G DFS sweep, else fixed MHz */
	int dwell_ms;
	atomic_int *stopping;
	pthread_t tid;
	int started;
};

int sw_dfs_start(struct sw_dfs_thread *dt, struct sw_engine *e, const char *dev,
		 int freq_mhz, int dwell_ms, atomic_int *stopping);
void sw_dfs_stop(struct sw_dfs_thread *dt);

/* HTTP/SSE server (http.c) */
struct sw_http_cfg {
	const char *listen;
	int port;
	const char *status_path;
	const char *wifi_src;
	const char *ble_dev;
	const char *dfs_dev;
};

int sw_http_run(struct sw_engine *e, const struct sw_http_cfg *cfg, atomic_int *stopping);

#endif
