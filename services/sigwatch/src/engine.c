// SPDX-License-Identifier: MIT
/* Unified counter-surveillance signature engine, Eye Spy decaying threat score,
 * behavioral detectors (Flock probe cadence, Deauth flood, BLE spam damper, Tracker persistence),
 * runtime rulepack loader/saver, and JSON serializers. */
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "sigwatch.h"

#define DECAY_INTERVAL_MS 60000u	/* Eye Spy: -1 point every 60s */
#define RESCORE_COOLDOWN_MS 120000u	/* Eye Spy: 120s per-device anti-stacking cooldown */
#define TRACKER_PERSIST_MS 180000u	/* 3 min continuous sighting -> persistent tracker */
#define DEAUTH_WIN_MS 5000u
#define DEAUTH_THRESHOLD 12
#define SPAM_WIN_MS 5000u
#define SPAM_DISTINCT_MACS 20
#define FLOCK_PROBE_WIN_MS 15000u

uint64_t sw_now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000ull + (uint64_t)t.tv_nsec / 1000000ull;
}

uint64_t sw_wall_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_REALTIME, &t);
	return (uint64_t)t.tv_sec * 1000ull + (uint64_t)t.tv_nsec / 1000000ull;
}

const char *sw_cat_name(enum sw_cat c)
{
	switch (c) {
	case SW_CAT_ALPR: return "ALPR";
	case SW_CAT_LE_GEAR: return "LE_GEAR";
	case SW_CAT_GLASSES_CAM: return "GLASSES_CAM";
	case SW_CAT_TRACKER: return "TRACKER";
	case SW_CAT_DRONE_RID: return "DRONE_RID";
	case SW_CAT_SKIMMER: return "SKIMMER";
	case SW_CAT_RF_ATTACK: return "RF_ATTACK";
	case SW_CAT_WATCHLIST: return "WATCHLIST";
	case SW_CAT_DFS_RADAR: return "DFS_RADAR";
	default: return "AMBIENT";
	}
}

enum sw_cat sw_cat_parse(const char *s)
{
	if (!s)
		return SW_CAT_WATCHLIST;
	if (!strcmp(s, "ALPR")) return SW_CAT_ALPR;
	if (!strcmp(s, "LE_GEAR")) return SW_CAT_LE_GEAR;
	if (!strcmp(s, "GLASSES_CAM")) return SW_CAT_GLASSES_CAM;
	if (!strcmp(s, "TRACKER")) return SW_CAT_TRACKER;
	if (!strcmp(s, "DRONE_RID")) return SW_CAT_DRONE_RID;
	if (!strcmp(s, "SKIMMER")) return SW_CAT_SKIMMER;
	if (!strcmp(s, "RF_ATTACK")) return SW_CAT_RF_ATTACK;
	if (!strcmp(s, "DFS_RADAR")) return SW_CAT_DFS_RADAR;
	return SW_CAT_WATCHLIST;
}

const char *sw_tier_name(enum sw_tier t)
{
	switch (t) {
	case SW_TIER_HIGH: return "HIGH";
	case SW_TIER_MEDIUM: return "MEDIUM";
	default: return "LOW";
	}
}

enum sw_tier sw_tier_parse(const char *s)
{
	if (!s)
		return SW_TIER_MEDIUM;
	if (!strcmp(s, "HIGH")) return SW_TIER_HIGH;
	if (!strcmp(s, "LOW")) return SW_TIER_LOW;
	return SW_TIER_MEDIUM;
}

const char *sw_band_name(enum sw_band b)
{
	switch (b) {
	case SW_BAND_2G: return "2.4G";
	case SW_BAND_5G: return "5G";
	case SW_BAND_6G: return "6G";
	case SW_BAND_BLE: return "BLE";
	case SW_BAND_DFS: return "DFS";
	default: return "?";
	}
}

const char *sw_threat_name(enum sw_threat_level lvl)
{
	switch (lvl) {
	case SW_THREAT_ALERT: return "ALERT";
	case SW_THREAT_CAUTION: return "CAUTION";
	default: return "CLEAR";
	}
}

void sw_mac_str(const uint8_t mac[6], char out[18])
{
	snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
		 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

int sw_parse_hex_bytes(const char *s, uint8_t *out, int max_bytes)
{
	if (!s || !out || max_bytes <= 0)
		return -1;
	int n = 0;
	int hi = -1;

	for (; *s; s++) {
		char c = *s;

		if (c == ':' || c == '-' || c == ' ')
			continue;
		int v = -1;

		if (c >= '0' && c <= '9') v = c - '0';
		else if (c >= 'a' && c <= 'f') v = 10 + c - 'a';
		else if (c >= 'A' && c <= 'F') v = 10 + c - 'A';
		else return -1;

		if (hi < 0) {
			hi = v;
		} else {
			if (n >= max_bytes)
				return -1;
			out[n++] = (uint8_t)((hi << 4) | v);
			hi = -1;
		}
	}
	return hi < 0 ? n : -1;
}

/* ---- Bounded String Builder ------------------------------------------------------------------- */

void sw_sb_init(struct sw_sb *sb, char *buf, size_t cap)
{
	sb->buf = buf;
	sb->cap = cap;
	sb->len = 0;
	sb->truncated = 0;
	if (cap > 0)
		buf[0] = '\0';
}

void sw_sb_puts(struct sw_sb *sb, const char *s)
{
	if (!s || sb->cap == 0)
		return;
	while (*s) {
		if (sb->len + 1 >= sb->cap) {
			sb->truncated = 1;
			break;
		}
		sb->buf[sb->len++] = *s++;
	}
	sb->buf[sb->len] = '\0';
}

void sw_sb_printf(struct sw_sb *sb, const char *fmt, ...)
{
	va_list ap;

	if (sb->cap == 0 || sb->len + 1 >= sb->cap) {
		sb->truncated = 1;
		return;
	}
	va_start(ap, fmt);
	int r = vsnprintf(sb->buf + sb->len, sb->cap - sb->len, fmt, ap);
	va_end(ap);
	if (r < 0) {
		sb->truncated = 1;
		return;
	}
	if ((size_t)r >= sb->cap - sb->len) {
		sb->len = sb->cap - 1;
		sb->buf[sb->len] = '\0';
		sb->truncated = 1;
	} else {
		sb->len += (size_t)r;
	}
}

void sw_sb_put_json_str(struct sw_sb *sb, const char *s)
{
	sw_sb_puts(sb, "\"");
	for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
		if (*p == '"' || *p == '\\')
			sw_sb_printf(sb, "\\%c", (char)*p);
		else if (*p == '\n')
			sw_sb_puts(sb, "\\n");
		else if (*p == '\r')
			sw_sb_puts(sb, "\\r");
		else if (*p == '\t')
			sw_sb_puts(sb, "\\t");
		else if (*p < 0x20 || *p == 0x7f)
			sw_sb_printf(sb, "\\u%04x", (unsigned)*p);
		else if (sb->len + 1 < sb->cap) {
			sb->buf[sb->len++] = (char)*p;
			sb->buf[sb->len] = '\0';
		} else {
			sb->truncated = 1;
		}
	}
	sw_sb_puts(sb, "\"");
}

static int ci_contains(const char *hay, const char *needle)
{
	if (!hay || !needle || !*needle)
		return 0;
	size_t nlen = strlen(needle);

	for (const char *h = hay; *h; h++) {
		size_t i = 0;

		while (i < nlen && h[i] && tolower((unsigned char)h[i]) == tolower((unsigned char)needle[i]))
			i++;
		if (i == nlen)
			return 1;
	}
	return 0;
}

static int ci_starts_with(const char *str, const char *prefix)
{
	if (!str || !prefix || !*prefix)
		return 0;
	while (*prefix) {
		if (!*str || tolower((unsigned char)*str) != tolower((unsigned char)*prefix))
			return 0;
		str++;
		prefix++;
	}
	return 1;
}

/* ---- Built-in Consolidated Signature Pack (SquachWatch + Flock-You + SignalSweep + Eye Spy + Unified Blue) ---- */

static void add_builtin(struct sw_engine *e, const char *id, const char *name,
			enum sw_cat cat, enum sw_tier tier, int weight,
			enum sw_match_kind kind, const char *hex_or_text, uint16_t u16)
{
	if (e->n_rules >= SW_MAX_RULES)
		return;
	struct sw_rule *r = &e->rules[e->n_rules++];

	memset(r, 0, sizeof(*r));
	snprintf(r->id, sizeof(r->id), "%s", id);
	snprintf(r->name, sizeof(r->name), "%s", name);
	r->cat = cat;
	r->tier = tier;
	r->weight = weight;
	r->kind = kind;
	r->u16 = u16;
	r->custom = 0;
	r->enabled = 1;

	if (kind == SW_MATCH_OUI)
		sw_parse_hex_bytes(hex_or_text, r->bytes, 3);
	else if (kind == SW_MATCH_MAC)
		sw_parse_hex_bytes(hex_or_text, r->bytes, 6);
	else if (kind == SW_MATCH_BLE_UUID128)
		sw_parse_hex_bytes(hex_or_text, r->bytes, 16);
	else if (hex_or_text)
		snprintf(r->text, sizeof(r->text), "%s", hex_or_text);
}

static void load_builtin_rules(struct sw_engine *e)
{
	/* 1. ALPR & Smart-City Gear (Flock Safety, Raven, Penguin, Genetec, Neology, ShotSpotter) */
	add_builtin(e, "alpr-flock-oui", "Flock Safety ALPR (IEEE MA-L)", SW_CAT_ALPR, SW_TIER_HIGH, 5,
		    SW_MATCH_OUI, "b4:1e:52", 0);
	add_builtin(e, "alpr-flock-ssid", "Flock Safety AP (Flock-)", SW_CAT_ALPR, SW_TIER_HIGH, 5,
		    SW_MATCH_SSID_PREFIX, "Flock-", 0);
	add_builtin(e, "alpr-flock-fs", "Flock Safety AP (FS-)", SW_CAT_ALPR, SW_TIER_MEDIUM, 4,
		    SW_MATCH_SSID_PREFIX, "FS-", 0);
	add_builtin(e, "alpr-flock-ble-uuid", "Flock Safety BLE Accessory", SW_CAT_ALPR, SW_TIER_HIGH, 5,
		    SW_MATCH_BLE_UUID128, "e8ccbb38-9532-46a8-9fe5-1814df172e6f", 0);
	add_builtin(e, "alpr-flock-ble-name", "Flock / Penguin BLE", SW_CAT_ALPR, SW_TIER_MEDIUM, 4,
		    SW_MATCH_BLE_NAME_SUB, "Flock", 0);
	add_builtin(e, "alpr-penguin-ble", "Flock Penguin Battery", SW_CAT_ALPR, SW_TIER_MEDIUM, 4,
		    SW_MATCH_BLE_NAME_SUB, "Penguin", 0);
	add_builtin(e, "alpr-raven-3100", "Raven Acoustic/Camera (0x3100)", SW_CAT_ALPR, SW_TIER_HIGH, 5,
		    SW_MATCH_BLE_UUID16, NULL, 0x3100);
	add_builtin(e, "alpr-raven-3200", "Raven Acoustic/Camera (0x3200)", SW_CAT_ALPR, SW_TIER_HIGH, 5,
		    SW_MATCH_BLE_UUID16, NULL, 0x3200);
	add_builtin(e, "alpr-raven-3300", "Raven Acoustic/Camera (0x3300)", SW_CAT_ALPR, SW_TIER_HIGH, 5,
		    SW_MATCH_BLE_UUID16, NULL, 0x3300);
	add_builtin(e, "alpr-raven-3400", "Raven Acoustic/Camera (0x3400)", SW_CAT_ALPR, SW_TIER_HIGH, 5,
		    SW_MATCH_BLE_UUID16, NULL, 0x3400);
	add_builtin(e, "alpr-raven-3500", "Raven Acoustic/Camera (0x3500)", SW_CAT_ALPR, SW_TIER_HIGH, 5,
		    SW_MATCH_BLE_UUID16, NULL, 0x3500);
	add_builtin(e, "alpr-genetec-ssid", "Genetec AutoVu ALPR", SW_CAT_ALPR, SW_TIER_MEDIUM, 4,
		    SW_MATCH_SSID_SUB, "AutoVu", 0);
	add_builtin(e, "alpr-neology-ssid", "Neology ALPR", SW_CAT_ALPR, SW_TIER_MEDIUM, 4,
		    SW_MATCH_SSID_SUB, "Neology", 0);
	add_builtin(e, "alpr-shotspotter", "ShotSpotter Acoustic Sensor", SW_CAT_ALPR, SW_TIER_MEDIUM, 4,
		    SW_MATCH_SSID_SUB, "ShotSpotter", 0);

	/* 2. Law Enforcement Gear (Axon BWC/Taser/Fleet, WatchGuard, Digital Ally) */
	add_builtin(e, "le-axon-oui1", "Axon Enterprise (OUI 00:25:df)", SW_CAT_LE_GEAR, SW_TIER_HIGH, 5,
		    SW_MATCH_OUI, "00:25:df", 0);
	add_builtin(e, "le-axon-oui2", "Axon Enterprise (OUI 84:e0:f4)", SW_CAT_LE_GEAR, SW_TIER_HIGH, 5,
		    SW_MATCH_OUI, "84:e0:f4", 0);
	add_builtin(e, "le-axon-ble-cid", "Axon BWC/Taser BLE (0x079A)", SW_CAT_LE_GEAR, SW_TIER_HIGH, 5,
		    SW_MATCH_BLE_COMPANY, NULL, 0x079a);
	add_builtin(e, "le-axon-ssid", "Axon Body/Fleet Wi-Fi", SW_CAT_LE_GEAR, SW_TIER_HIGH, 5,
		    SW_MATCH_SSID_PREFIX, "Axon", 0);
	add_builtin(e, "le-axon-bwc-ble", "Axon BWCDEVICE BLE", SW_CAT_LE_GEAR, SW_TIER_HIGH, 5,
		    SW_MATCH_BLE_NAME_SUB, "BWCDEVICE", 0);
	add_builtin(e, "le-axon-taser-ble", "Axon TASER BLE", SW_CAT_LE_GEAR, SW_TIER_HIGH, 5,
		    SW_MATCH_BLE_NAME_SUB, "TASER", 0);
	add_builtin(e, "le-watchguard", "WatchGuard / Motorola V300", SW_CAT_LE_GEAR, SW_TIER_MEDIUM, 4,
		    SW_MATCH_SSID_SUB, "WatchGuard", 0);
	add_builtin(e, "le-digitalally", "Digital Ally Body/In-Car", SW_CAT_LE_GEAR, SW_TIER_MEDIUM, 4,
		    SW_MATCH_SSID_SUB, "DigitalAlly", 0);

	/* 3. Smart Glasses & Surveillance Cameras (Ray-Ban Meta, Ring, Covert Cams) */
	add_builtin(e, "cam-meta-fd5f", "Ray-Ban Meta Smart Glasses (0xFD5F)", SW_CAT_GLASSES_CAM, SW_TIER_HIGH, 4,
		    SW_MATCH_BLE_UUID16, NULL, 0xfd5f);
	add_builtin(e, "cam-meta-cid1", "Meta Platforms BLE (0x01AB)", SW_CAT_GLASSES_CAM, SW_TIER_MEDIUM, 3,
		    SW_MATCH_BLE_COMPANY, NULL, 0x01ab);
	add_builtin(e, "cam-meta-cid2", "Meta Platforms BLE (0x058E)", SW_CAT_GLASSES_CAM, SW_TIER_MEDIUM, 3,
		    SW_MATCH_BLE_COMPANY, NULL, 0x058e);
	add_builtin(e, "cam-meta-name", "Ray-Ban Meta BLE Name", SW_CAT_GLASSES_CAM, SW_TIER_HIGH, 4,
		    SW_MATCH_BLE_NAME_SUB, "RB Meta", 0);
	add_builtin(e, "cam-ring-ssid", "Ring Camera Setup AP", SW_CAT_GLASSES_CAM, SW_TIER_LOW, 1,
		    SW_MATCH_SSID_PREFIX, "Ring-", 0);
	add_builtin(e, "cam-ring-ble", "Ring Doorbell/Cam BLE", SW_CAT_GLASSES_CAM, SW_TIER_LOW, 1,
		    SW_MATCH_BLE_NAME_SUB, "Ring", 0);
	add_builtin(e, "cam-covert-mv", "Covert Mini-Cam AP (MV/V380)", SW_CAT_GLASSES_CAM, SW_TIER_MEDIUM, 3,
		    SW_MATCH_SSID_PREFIX, "MV", 0);
	add_builtin(e, "cam-covert-ipc", "Covert IP Camera AP (IPC-)", SW_CAT_GLASSES_CAM, SW_TIER_MEDIUM, 2,
		    SW_MATCH_SSID_PREFIX, "IPC-", 0);

	/* 4. Personal Trackers (Tile, Samsung SmartTag, Google Find My Device; Apple DULT handled behaviorally) */
	add_builtin(e, "trk-tile-feed", "Tile Tracker (0xFEED)", SW_CAT_TRACKER, SW_TIER_MEDIUM, 2,
		    SW_MATCH_BLE_UUID16, NULL, 0xfeed);
	add_builtin(e, "trk-smarttag-fd5a", "Samsung SmartTag (0xFD5A)", SW_CAT_TRACKER, SW_TIER_MEDIUM, 2,
		    SW_MATCH_BLE_UUID16, NULL, 0xfd5a);
	add_builtin(e, "trk-google-fmd", "Google Find My Device (0xFEAA)", SW_CAT_TRACKER, SW_TIER_LOW, 1,
		    SW_MATCH_BLE_UUID16, NULL, 0xfeaa);
	add_builtin(e, "trk-chipolo", "Chipolo Tracker (0xFE65)", SW_CAT_TRACKER, SW_TIER_MEDIUM, 2,
		    SW_MATCH_BLE_UUID16, NULL, 0xfe65);

	/* 5. Drone OUI Fallbacks (Full ASTM F3411 Remote ID decoded in rid.c) */
	add_builtin(e, "drone-dji-oui1", "DJI Drone (OUI 60:60:1f)", SW_CAT_DRONE_RID, SW_TIER_MEDIUM, 3,
		    SW_MATCH_OUI, "60:60:1f", 0);
	add_builtin(e, "drone-dji-oui2", "DJI Drone (OUI 34:d2:62)", SW_CAT_DRONE_RID, SW_TIER_MEDIUM, 3,
		    SW_MATCH_OUI, "34:d2:62", 0);
	add_builtin(e, "drone-dji-oui3", "DJI Drone (OUI 48:1c:b9)", SW_CAT_DRONE_RID, SW_TIER_MEDIUM, 3,
		    SW_MATCH_OUI, "48:1c:b9", 0);
	add_builtin(e, "drone-parrot-oui", "Parrot Drone (OUI a0:14:3d)", SW_CAT_DRONE_RID, SW_TIER_MEDIUM, 3,
		    SW_MATCH_OUI, "a0:14:3d", 0);
	add_builtin(e, "drone-skydio-oui", "Skydio Drone (OUI 38:1d:14)", SW_CAT_DRONE_RID, SW_TIER_MEDIUM, 3,
		    SW_MATCH_OUI, "38:1d:14", 0);
	add_builtin(e, "drone-dji-ssid", "DJI Aircraft AP", SW_CAT_DRONE_RID, SW_TIER_MEDIUM, 3,
		    SW_MATCH_SSID_PREFIX, "DJI-", 0);

	/* 6. Financial / Bluetooth Card Skimmers (SquachWatch rules) */
	add_builtin(e, "skim-hc05", "BT Skimmer Module (HC-05)", SW_CAT_SKIMMER, SW_TIER_MEDIUM, 4,
		    SW_MATCH_BLE_NAME_SUB, "HC-05", 0);
	add_builtin(e, "skim-hc06", "BT Skimmer Module (HC-06)", SW_CAT_SKIMMER, SW_TIER_MEDIUM, 4,
		    SW_MATCH_BLE_NAME_SUB, "HC-06", 0);
	add_builtin(e, "skim-rnbt", "BT Skimmer Module (RNBT-)", SW_CAT_SKIMMER, SW_TIER_MEDIUM, 4,
		    SW_MATCH_BLE_NAME_SUB, "RNBT-", 0);
	add_builtin(e, "skim-spp", "BT Skimmer Module (BT04-A)", SW_CAT_SKIMMER, SW_TIER_MEDIUM, 4,
		    SW_MATCH_BLE_NAME_SUB, "BT04-A", 0);

	/* 7. RF Attack & Audit Tools (Flipper Zero, Pwnagotchi, WiFi Pineapple, ESP Deauther) */
	add_builtin(e, "rf-flipper-3081", "Flipper Zero (0x3081)", SW_CAT_RF_ATTACK, SW_TIER_HIGH, 4,
		    SW_MATCH_BLE_UUID16, NULL, 0x3081);
	add_builtin(e, "rf-flipper-3082", "Flipper Zero (0x3082)", SW_CAT_RF_ATTACK, SW_TIER_HIGH, 4,
		    SW_MATCH_BLE_UUID16, NULL, 0x3082);
	add_builtin(e, "rf-flipper-3083", "Flipper Zero (0x3083)", SW_CAT_RF_ATTACK, SW_TIER_HIGH, 4,
		    SW_MATCH_BLE_UUID16, NULL, 0x3083);
	add_builtin(e, "rf-flipper-name", "Flipper Zero BLE Name", SW_CAT_RF_ATTACK, SW_TIER_MEDIUM, 3,
		    SW_MATCH_BLE_NAME_SUB, "Flipper", 0);
	add_builtin(e, "rf-pwnagotchi", "Pwnagotchi Beacon", SW_CAT_RF_ATTACK, SW_TIER_HIGH, 5,
		    SW_MATCH_MAC, "de:ad:be:ef:de:ad", 0);
	add_builtin(e, "rf-pwnagotchi-ssid", "Pwnagotchi SSID (pwned)", SW_CAT_RF_ATTACK, SW_TIER_MEDIUM, 3,
		    SW_MATCH_SSID_SUB, "pwnagotchi", 0);
	add_builtin(e, "rf-pineapple", "WiFi Pineapple AP", SW_CAT_RF_ATTACK, SW_TIER_HIGH, 5,
		    SW_MATCH_SSID_PREFIX, "Pineapple_", 0);
	add_builtin(e, "rf-marauder", "ESP32 Marauder / Deauther", SW_CAT_RF_ATTACK, SW_TIER_HIGH, 5,
		    SW_MATCH_SSID_SUB, "pwned", 0);
}

static enum sw_threat_level score_to_level(int score)
{
	if (score >= 6)
		return SW_THREAT_ALERT;
	if (score >= 3)
		return SW_THREAT_CAUTION;
	return SW_THREAT_CLEAR;
}

static void apply_decay_locked(struct sw_engine *e, uint64_t now_ms)
{
	if (e->last_decay_ms == 0) {
		e->last_decay_ms = now_ms;
		return;
	}
	if (now_ms > e->last_decay_ms) {
		uint64_t steps = (now_ms - e->last_decay_ms) / DECAY_INTERVAL_MS;

		if (steps > 0) {
			if (e->threat_score > 0) {
				e->threat_score = (int)((uint64_t)e->threat_score > steps ?
							(uint64_t)e->threat_score - steps : 0);
			}
			e->last_decay_ms += steps * DECAY_INTERVAL_MS;
		}
	}
	e->st.threat_score = e->threat_score;
	e->st.threat_level = score_to_level(e->threat_score);
}

static int is_allowlisted_locked(const struct sw_engine *e, const uint8_t mac[6], const char *label)
{
	for (int i = 0; i < e->n_allow; i++) {
		const struct sw_allow_entry *a = &e->allow[i];

		if (a->is_mac) {
			if (a->mac_len > 0 && memcmp(mac, a->mac, (size_t)a->mac_len) == 0)
				return 1;
		} else if (a->text[0] && label && label[0]) {
			if (ci_contains(label, a->text))
				return 1;
		}
	}
	return 0;
}

static inline uint32_t mac_hash(const uint8_t mac[6], int is_ble)
{
	uint32_t h = (uint32_t)is_ble * 0x9e3779b1u;

	h ^= (uint32_t)mac[0] | ((uint32_t)mac[1] << 8) | ((uint32_t)mac[2] << 16) | ((uint32_t)mac[3] << 24);
	h *= 0x85ebca6bu;
	h ^= (uint32_t)mac[4] | ((uint32_t)mac[5] << 8);
	h ^= h >> 16;
	return h & (SW_HASH_SZ - 1u);
}

static void hash_rebuild_locked(struct sw_engine *e)
{
	for (int i = 0; i < SW_HASH_SZ; i++)
		e->hash_slot[i] = -1;
	e->n_sightings_used = 0;
	for (int i = 0; i < SW_MAX_SIGHTINGS; i++) {
		if (!e->sightings[i].used)
			continue;
		e->n_sightings_used++;
		uint32_t h = mac_hash(e->sightings[i].mac, e->sightings[i].is_ble);

		while (e->hash_slot[h] >= 0)
			h = (h + 1u) & (SW_HASH_SZ - 1u);
		e->hash_slot[h] = (int16_t)i;
	}
}

static inline uint32_t u16_bloom_bit(uint16_t v)
{
	return ((uint32_t)v ^ ((uint32_t)v >> 6)) & 1023u;
}

static void rebuild_rule_index_locked(struct sw_engine *e)
{
	memset(e->oui_b0_mask, 0, sizeof(e->oui_b0_mask));
	memset(e->uuid16_mask, 0, sizeof(e->uuid16_mask));
	memset(e->cid_mask, 0, sizeof(e->cid_mask));
	e->n_oui_mac = 0;
	e->n_ssid = 0;
	e->n_ble_name = 0;
	e->n_ble_u16 = 0;
	e->n_ble_u128 = 0;
	e->n_ble_cid = 0;

	for (int i = 0; i < e->n_rules; i++) {
		const struct sw_rule *r = &e->rules[i];

		if (!r->enabled)
			continue;
		switch (r->kind) {
		case SW_MATCH_OUI:
		case SW_MATCH_MAC: {
			uint8_t b0 = r->bytes[0];

			e->oui_b0_mask[b0 >> 6] |= 1ull << (b0 & 63u);
			e->idx_oui_mac[e->n_oui_mac++] = (uint16_t)i;
			break;
		}
		case SW_MATCH_SSID_PREFIX:
		case SW_MATCH_SSID_SUB:
			e->idx_ssid[e->n_ssid++] = (uint16_t)i;
			break;
		case SW_MATCH_BLE_NAME_SUB:
			e->idx_ble_name[e->n_ble_name++] = (uint16_t)i;
			break;
		case SW_MATCH_BLE_UUID16: {
			uint32_t b = u16_bloom_bit(r->u16);

			e->uuid16_mask[b >> 6] |= 1ull << (b & 63u);
			e->idx_ble_u16[e->n_ble_u16++] = (uint16_t)i;
			break;
		}
		case SW_MATCH_BLE_UUID128:
			e->idx_ble_u128[e->n_ble_u128++] = (uint16_t)i;
			break;
		case SW_MATCH_BLE_COMPANY: {
			uint32_t b = u16_bloom_bit(r->u16);

			e->cid_mask[b >> 6] |= 1ull << (b & 63u);
			e->idx_ble_cid[e->n_ble_cid++] = (uint16_t)i;
			break;
		}
		default:
			break;
		}
	}
}

static struct sw_sighting *find_or_alloc_sighting(struct sw_engine *e, const uint8_t mac[6], int is_ble,
						  uint64_t now_ms)
{
	/* O(1) open-addressing hash lookup */
	uint32_t h = mac_hash(mac, is_ble);

	while (e->hash_slot[h] >= 0) {
		int idx = e->hash_slot[h];
		struct sw_sighting *s = &e->sightings[idx];

		if (s->used && s->is_ble == is_ble && memcmp(s->mac, mac, 6) == 0)
			return s;
		h = (h + 1u) & (SW_HASH_SZ - 1u);
	}

	int idx = -1;

	if (e->n_sightings_used < SW_MAX_SIGHTINGS) {
		for (int i = 0; i < SW_MAX_SIGHTINGS; i++) {
			if (!e->sightings[i].used) {
				idx = i;
				break;
			}
		}
		if (idx >= 0) {
			e->n_sightings_used++;
			e->hash_slot[h] = (int16_t)idx;
		}
	}
	if (idx < 0) {
		/* Table full: evict oldest ambient sighting (or oldest any) and rebuild hash index */
		int oldest_ambient = -1, oldest_any = 0;
		uint64_t oldest_ambient_ts = ~0ull, oldest_any_ts = ~0ull;

		for (int i = 0; i < SW_MAX_SIGHTINGS; i++) {
			struct sw_sighting *s = &e->sightings[i];

			if (s->cat == SW_CAT_NONE && s->last_seen_ms < oldest_ambient_ts) {
				oldest_ambient_ts = s->last_seen_ms;
				oldest_ambient = i;
			}
			if (s->last_seen_ms < oldest_any_ts) {
				oldest_any_ts = s->last_seen_ms;
				oldest_any = i;
			}
		}
		idx = oldest_ambient >= 0 ? oldest_ambient : oldest_any;
		struct sw_sighting *s = &e->sightings[idx];

		memset(s, 0, sizeof(*s));
		s->used = 1;
		memcpy(s->mac, mac, 6);
		s->is_ble = is_ble;
		s->rssi_dbm = -128;
		s->rssi_max = -128;
		s->first_seen_ms = now_ms;
		s->last_seen_ms = now_ms;
		hash_rebuild_locked(e);
		return s;
	}

	struct sw_sighting *s = &e->sightings[idx];

	memset(s, 0, sizeof(*s));
	s->used = 1;
	memcpy(s->mac, mac, 6);
	s->is_ble = is_ble;
	s->rssi_dbm = -128;
	s->rssi_max = -128;
	s->first_seen_ms = now_ms;
	s->last_seen_ms = now_ms;
	return s;
}

static void record_alert_locked(struct sw_engine *e, uint64_t ts_ms, const uint8_t mac[6], int is_ble,
				enum sw_band band, uint16_t freq_mhz, int8_t rssi_dbm,
				enum sw_cat cat, enum sw_tier tier, int weight, int add_score,
				const char *rule_id, const char *rule_name, const char *detail,
				const struct sw_gps *gps)
{
	if (add_score && weight > 0) {
		e->threat_score += weight;
		if (e->threat_score > 100)
			e->threat_score = 100;
		e->st.threat_score = e->threat_score;
		e->st.threat_level = score_to_level(e->threat_score);
	}

	e->st.total_alerts++;
	if (cat > SW_CAT_NONE && cat < SW_CAT_COUNT)
		e->st.cat_hits[cat]++;

	struct sw_alert *a = &e->alerts[e->alert_head];

	memset(a, 0, sizeof(*a));
	a->seq = ++e->alert_seq;
	a->ts_ms = sw_wall_ms();
	(void)ts_ms;
	memcpy(a->mac, mac, 6);
	a->is_ble = is_ble;
	a->band = band;
	a->freq_mhz = freq_mhz;
	a->rssi_dbm = rssi_dbm;
	a->cat = cat;
	a->tier = tier;
	a->weight = weight;
	a->score_after = e->threat_score;
	snprintf(a->rule_id, sizeof(a->rule_id), "%s", rule_id ? rule_id : "");
	snprintf(a->rule_name, sizeof(a->rule_name), "%s", rule_name ? rule_name : "");
	snprintf(a->detail, sizeof(a->detail), "%s", detail ? detail : "");
	if (gps && gps->valid)
		a->gps = *gps;

	e->alert_head = (e->alert_head + 1) % SW_MAX_ALERTS;
	if (e->alert_count < SW_MAX_ALERTS)
		e->alert_count++;
}

static void apply_match_locked(struct sw_engine *e, struct sw_sighting *s, uint64_t now_ms,
			       enum sw_cat cat, enum sw_tier tier, int weight,
			       const char *rule_id, const char *rule_name, const char *detail)
{
	/* Upgrade sighting if new match has higher tier/weight or sighting was ambient */
	if (s->cat == SW_CAT_NONE || tier > s->tier || (tier == s->tier && weight > s->weight)) {
		s->cat = cat;
		s->tier = tier;
		s->weight = weight;
		snprintf(s->rule_id, sizeof(s->rule_id), "%s", rule_id);
		snprintf(s->rule_name, sizeof(s->rule_name), "%s", rule_name);
	}
	e->st.total_matches++;

	if (s->allowlisted)
		return;

	/* Eye Spy 120-second per-device re-score cooldown */
	int should_score = (s->last_scored_ms == 0 || now_ms - s->last_scored_ms >= RESCORE_COOLDOWN_MS);

	if (should_score) {
		s->last_scored_ms = now_ms;
		record_alert_locked(e, now_ms, s->mac, s->is_ble, s->band, s->freq_mhz, s->rssi_dbm,
				    cat, tier, weight, 1, rule_id, rule_name, detail, &s->gps);
	}
}

/* Behavioral detector: Flock rapid ascending-channel wildcard probe requests */
static int check_flock_probe_cadence(struct sw_engine *e, const struct sw_wifi_frame *f)
{
	if (f->subtype != 0x04 || f->ssid_len != 0 || f->channel == 0 || f->channel > 14)
		return 0;

	int free_i = -1, oldest_i = 0;
	uint64_t oldest_ts = ~0ull;
	struct sw_probe_state *ps = NULL;

	for (int i = 0; i < SW_MAX_PROBE_TRACK; i++) {
		if (!e->probes[i].used) {
			if (free_i < 0)
				free_i = i;
			continue;
		}
		if (memcmp(e->probes[i].mac, f->sa, 6) == 0) {
			ps = &e->probes[i];
			break;
		}
		if (e->probes[i].last_ms < oldest_ts) {
			oldest_ts = e->probes[i].last_ms;
			oldest_i = i;
		}
	}
	if (!ps) {
		int idx = free_i >= 0 ? free_i : oldest_i;

		ps = &e->probes[idx];
		memset(ps, 0, sizeof(*ps));
		ps->used = 1;
		memcpy(ps->mac, f->sa, 6);
		ps->window_start_ms = f->ts_ms;
	}
	if (f->ts_ms - ps->window_start_ms > FLOCK_PROBE_WIN_MS) {
		ps->window_start_ms = f->ts_ms;
		ps->chan_mask = 0;
		ps->wildcard_count = 0;
		ps->ascending_steps = 0;
		ps->sweep_cycles = 0;
		ps->last_ch = 0;
	}
	uint64_t dt = ps->last_ms ? (f->ts_ms - ps->last_ms) : 0;

	if (ps->last_ch > 0 && f->channel > ps->last_ch && dt <= 350u) {
		ps->ascending_steps++;
	} else if (ps->last_ch >= 7 && f->channel <= 3 && ps->ascending_steps >= 4 &&
		   __builtin_popcount(ps->chan_mask) >= 6) {
		/* Completed one full rapid ascending sweep and wrapped back to low channels. */
		ps->sweep_cycles++;
		ps->chan_mask = 0;
		ps->ascending_steps = 0;
	}
	ps->last_ch = f->channel;
	ps->last_ms = f->ts_ms;
	ps->chan_mask |= (1u << (f->channel - 1u));
	ps->wildcard_count++;

	int n_ch = __builtin_popcount(ps->chan_mask);

	/* Require >= 2 consecutive rapid ascending wildcard sweeps so a one-shot IoT/STA channel scan
	 * does not false-trigger. */
	if (ps->sweep_cycles >= 1 && n_ch >= 6 && ps->ascending_steps >= 4 &&
	    (ps->last_alert_ms == 0 || f->ts_ms - ps->last_alert_ms >= RESCORE_COOLDOWN_MS)) {
		ps->last_alert_ms = f->ts_ms;
		return 1;
	}
	return 0;
}

void sw_engine_on_wifi(struct sw_engine *e, const struct sw_wifi_frame *f)
{
	if (!e || !f)
		return;

	pthread_mutex_lock(&e->lock);
	apply_decay_locked(e, f->ts_ms);

	e->st.wifi_frames++;
	if (f->band == SW_BAND_2G) e->st.wifi_2g++;
	else if (f->band == SW_BAND_5G) e->st.wifi_5g++;
	else if (f->band == SW_BAND_6G) e->st.wifi_6g++;

	if (f->gps.valid) {
		e->last_gps = f->gps;
		e->last_gps_ms = f->ts_ms;
	}

	/* Wi-Fi Deauth / Disassoc flood behavioral detection */
	if (f->subtype == 0x0c || f->subtype == 0x0a) {
		e->st.deauth_frames++;
		if (f->ts_ms - e->deauth_win_ms > DEAUTH_WIN_MS) {
			e->deauth_win_ms = f->ts_ms;
			e->deauth_win_cnt = 0;
		}
		e->deauth_win_cnt++;
		if (e->deauth_win_cnt >= DEAUTH_THRESHOLD &&
		    (e->deauth_last_alert_ms == 0 || f->ts_ms - e->deauth_last_alert_ms >= 30000u)) {
			e->deauth_last_alert_ms = f->ts_ms;
			char det[96];

			snprintf(det, sizeof(det), "%d deauth/disassoc frames in 5s (%s %u MHz)",
				 e->deauth_win_cnt, sw_band_name(f->band), f->freq_mhz);
			record_alert_locked(e, f->ts_ms, f->sa, 0, f->band, f->freq_mhz, f->rssi_dbm,
					    SW_CAT_RF_ATTACK, SW_TIER_HIGH, 5, 1,
					    "rf-deauth-flood", "Wi-Fi Deauth Flood", det, &f->gps);
		}
	}

	struct sw_sighting *s = find_or_alloc_sighting(e, f->sa, 0, f->ts_ms);

	s->band = f->band;
	s->freq_mhz = f->freq_mhz;
	s->channel = f->channel;
	if (f->rssi_dbm != -128) {
		s->rssi_dbm = f->rssi_dbm;
		if (s->rssi_max == -128 || f->rssi_dbm > s->rssi_max)
			s->rssi_max = f->rssi_dbm;
	}
	s->last_seen_ms = f->ts_ms;
	s->hits++;
	if (f->ssid_len > 0 && f->ssid[0])
		snprintf(s->label, sizeof(s->label), "%s", f->ssid);
	if (f->gps.valid)
		s->gps = f->gps;
	else if (e->last_gps.valid && f->ts_ms - e->last_gps_ms < 5000u)
		s->gps = e->last_gps;

	s->allowlisted = is_allowlisted_locked(e, f->sa, s->label);

	/* 1. ASTM F3411 OpenDroneID in Wi-Fi Beacon or NAN */
	if (f->rid.valid) {
		e->st.rid_decoded++;
		if (f->rid.uas_id[0])
			snprintf(s->rid.uas_id, sizeof(s->rid.uas_id), "%s", f->rid.uas_id);
		if (f->rid.operator_id[0])
			snprintf(s->rid.operator_id, sizeof(s->rid.operator_id), "%s", f->rid.operator_id);
		if (f->rid.has_loc) {
			s->rid.has_loc = 1;
			s->rid.lat = f->rid.lat;
			s->rid.lon = f->rid.lon;
			s->rid.alt_m = f->rid.alt_m;
			s->rid.speed_ms = f->rid.speed_ms;
			s->rid.heading_deg = f->rid.heading_deg;
		}
		if (f->rid.has_pilot) {
			s->rid.has_pilot = 1;
			s->rid.pilot_lat = f->rid.pilot_lat;
			s->rid.pilot_lon = f->rid.pilot_lon;
		}
		snprintf(s->rid.transport, sizeof(s->rid.transport), "%s", f->rid.transport);
		s->rid.valid = 1;

		char det[128];

		snprintf(det, sizeof(det), "RemoteID (%s) UAS=%s",
			 s->rid.transport, s->rid.uas_id[0] ? s->rid.uas_id : "unknown");
		apply_match_locked(e, s, f->ts_ms, SW_CAT_DRONE_RID, SW_TIER_HIGH, 4,
				   "rid-wifi-odid", "Drone Remote ID (ASTM F3411)", det);
	}

	/* 2. Pre-indexed fast-path Wi-Fi rule matching */
	if (e->oui_b0_mask[f->sa[0] >> 6] & (1ull << (f->sa[0] & 63u))) {
		for (int k = 0; k < e->n_oui_mac; k++) {
			const struct sw_rule *r = &e->rules[e->idx_oui_mac[k]];
			int hit = (r->kind == SW_MATCH_OUI) ? (memcmp(f->sa, r->bytes, 3) == 0) :
							      (memcmp(f->sa, r->bytes, 6) == 0);

			if (hit) {
				char det[128];

				snprintf(det, sizeof(det), "%s %u MHz SSID=%s",
					 sw_band_name(f->band), f->freq_mhz, f->ssid[0] ? f->ssid : "<hidden>");
				apply_match_locked(e, s, f->ts_ms, r->cat, r->tier, r->weight, r->id, r->name, det);
			}
		}
	}
	if (f->ssid_len > 0 && f->ssid[0]) {
		for (int k = 0; k < e->n_ssid; k++) {
			const struct sw_rule *r = &e->rules[e->idx_ssid[k]];
			int hit = (r->kind == SW_MATCH_SSID_PREFIX) ? ci_starts_with(f->ssid, r->text) :
								      ci_contains(f->ssid, r->text);

			if (hit) {
				char det[128];

				snprintf(det, sizeof(det), "%s %u MHz SSID=%s",
					 sw_band_name(f->band), f->freq_mhz, f->ssid);
				apply_match_locked(e, s, f->ts_ms, r->cat, r->tier, r->weight, r->id, r->name, det);
			}
		}
	}

	/* 3. Flock ascending-channel wildcard probe cadence */
	if (check_flock_probe_cadence(e, f)) {
		apply_match_locked(e, s, f->ts_ms, SW_CAT_ALPR, SW_TIER_MEDIUM, 3,
				   "alpr-probe-cadence", "Flock-like Ascending Wildcard Probe Sweep",
				   "Rapid ascending-channel empty-SSID probe cadence");
	}

	pthread_mutex_unlock(&e->lock);
}

void sw_engine_on_ble(struct sw_engine *e, const struct sw_ble_adv *a)
{
	if (!e || !a)
		return;

	pthread_mutex_lock(&e->lock);
	apply_decay_locked(e, a->ts_ms);
	e->st.ble_advs++;

	/* SignalSweep BLE spam storm damper (AppleJuice / FastPair / SwiftPair random-MAC flood):
	 * count DISTINCT randomized MAC addresses in the 5s window so normal nearby iPhones/Macs
	 * repeating Continuity beacons on 2-5 MACs never false-trigger. */
	if (a->ble_spam_candidate) {
		if (a->ts_ms - e->spam_win_ms > SPAM_WIN_MS) {
			e->spam_win_ms = a->ts_ms;
			e->spam_win_cnt = 0;
			e->spam_mac_cnt = 0;
		}
		e->spam_win_cnt++;
		int seen = 0;

		for (int i = 0; i < e->spam_mac_cnt; i++) {
			if (memcmp(e->spam_macs[i], a->mac, 6) == 0) {
				seen = 1;
				break;
			}
		}
		if (!seen && e->spam_mac_cnt < SW_MAX_SPAM_MACS) {
			memcpy(e->spam_macs[e->spam_mac_cnt], a->mac, 6);
			e->spam_mac_cnt++;
		}
		if (e->spam_mac_cnt >= SPAM_DISTINCT_MACS) {
			e->st.spam_suppressed++;
			if (e->spam_last_alert_ms == 0 || a->ts_ms - e->spam_last_alert_ms >= 30000u) {
				e->spam_last_alert_ms = a->ts_ms;
				char det[96];

				snprintf(det, sizeof(det), "%d distinct random-MAC spoofed BLE advs in 5s (%d pkts)",
					 e->spam_mac_cnt, e->spam_win_cnt);
				record_alert_locked(e, a->ts_ms, a->mac, 1, SW_BAND_BLE, 2402, a->rssi_dbm,
						    SW_CAT_RF_ATTACK, SW_TIER_HIGH, 5, 1,
						    "rf-ble-spam", "BLE Spoofing / Spam Storm", det,
						    e->last_gps.valid ? &e->last_gps : NULL);
			}
			pthread_mutex_unlock(&e->lock);
			return;
		}
	}

	struct sw_sighting *s = find_or_alloc_sighting(e, a->mac, 1, a->ts_ms);

	s->band = SW_BAND_BLE;
	s->addr_type = a->addr_type;
	s->channel = a->channel;
	s->freq_mhz = a->channel == 37 ? 2402 : a->channel == 38 ? 2426 : a->channel == 39 ? 2480 : 2402;
	s->rssi_dbm = a->rssi_dbm;
	if (s->rssi_max == -128 || a->rssi_dbm > s->rssi_max)
		s->rssi_max = a->rssi_dbm;
	s->last_seen_ms = a->ts_ms;
	s->hits++;
	if (a->name[0])
		snprintf(s->label, sizeof(s->label), "%s", a->name);
	if (e->last_gps.valid && a->ts_ms - e->last_gps_ms < 5000u)
		s->gps = e->last_gps;

	s->allowlisted = is_allowlisted_locked(e, a->mac, s->label);

	/* 1. ASTM F3411 OpenDroneID over BLE Service Data 0xFFFA */
	if (a->rid.valid) {
		e->st.rid_decoded++;
		if (a->rid.uas_id[0])
			snprintf(s->rid.uas_id, sizeof(s->rid.uas_id), "%s", a->rid.uas_id);
		if (a->rid.operator_id[0])
			snprintf(s->rid.operator_id, sizeof(s->rid.operator_id), "%s", a->rid.operator_id);
		if (a->rid.has_loc) {
			s->rid.has_loc = 1;
			s->rid.lat = a->rid.lat;
			s->rid.lon = a->rid.lon;
			s->rid.alt_m = a->rid.alt_m;
			s->rid.speed_ms = a->rid.speed_ms;
			s->rid.heading_deg = a->rid.heading_deg;
		}
		if (a->rid.has_pilot) {
			s->rid.has_pilot = 1;
			s->rid.pilot_lat = a->rid.pilot_lat;
			s->rid.pilot_lon = a->rid.pilot_lon;
		}
		snprintf(s->rid.transport, sizeof(s->rid.transport), "BLE");
		s->rid.valid = 1;

		char det[128];

		snprintf(det, sizeof(det), "RemoteID (BLE 0xFFFA) UAS=%s",
			 s->rid.uas_id[0] ? s->rid.uas_id : "unknown");
		apply_match_locked(e, s, a->ts_ms, SW_CAT_DRONE_RID, SW_TIER_HIGH, 4,
				   "rid-ble-odid", "Drone Remote ID (BLE ASTM F3411)", det);
	}

	/* 2. Apple AirTag / Find My DULT separated-from-owner beacon */
	if (a->dult_separated) {
		int persist = (a->ts_ms - s->first_seen_ms >= TRACKER_PERSIST_MS);

		if (persist)
			s->persistent = 1;
		apply_match_locked(e, s, a->ts_ms, SW_CAT_TRACKER,
				   persist ? SW_TIER_HIGH : SW_TIER_MEDIUM,
				   persist ? 4 : 2,
				   "trk-airtag-dult",
				   persist ? "Apple AirTag/FindMy (Persistent!)" : "Apple AirTag / Find My Separated",
				   persist ? "Separated Find My beacon persisting >3 min" : "Apple Find My offline-finding beacon");
	}

	/* 3. Pre-indexed fast-path BLE rule matching */
	if (e->oui_b0_mask[a->mac[0] >> 6] & (1ull << (a->mac[0] & 63u))) {
		for (int k = 0; k < e->n_oui_mac; k++) {
			const struct sw_rule *r = &e->rules[e->idx_oui_mac[k]];
			int hit = (r->kind == SW_MATCH_OUI) ? (memcmp(a->mac, r->bytes, 3) == 0) :
							      (memcmp(a->mac, r->bytes, 6) == 0);

			if (hit) {
				char det[128];

				snprintf(det, sizeof(det), "BLE ch%u RSSI %d dBm%s%s",
					 a->channel, a->rssi_dbm, a->name[0] ? " name=" : "", a->name);
				apply_match_locked(e, s, a->ts_ms, r->cat, r->tier, r->weight, r->id, r->name, det);
			}
		}
	}
	if (a->name[0]) {
		for (int k = 0; k < e->n_ble_name; k++) {
			const struct sw_rule *r = &e->rules[e->idx_ble_name[k]];

			if (ci_contains(a->name, r->text)) {
				char det[128];

				snprintf(det, sizeof(det), "BLE ch%u RSSI %d dBm name=%s",
					 a->channel, a->rssi_dbm, a->name);
				apply_match_locked(e, s, a->ts_ms, r->cat, r->tier, r->weight, r->id, r->name, det);
			}
		}
	}
	if (a->has_company) {
		uint32_t b = u16_bloom_bit(a->company_id);

		if (e->cid_mask[b >> 6] & (1ull << (b & 63u))) {
			for (int k = 0; k < e->n_ble_cid; k++) {
				const struct sw_rule *r = &e->rules[e->idx_ble_cid[k]];

				if (r->u16 == a->company_id) {
					char det[128];

					snprintf(det, sizeof(det), "BLE ch%u RSSI %d dBm CID=0x%04x",
						 a->channel, a->rssi_dbm, a->company_id);
					apply_match_locked(e, s, a->ts_ms, r->cat, r->tier, r->weight, r->id, r->name, det);
				}
			}
		}
	}
	for (int u = 0; u < a->n_uuid16; u++) {
		uint32_t b = u16_bloom_bit(a->uuid16[u]);

		if (!(e->uuid16_mask[b >> 6] & (1ull << (b & 63u))))
			continue;
		for (int k = 0; k < e->n_ble_u16; k++) {
			const struct sw_rule *r = &e->rules[e->idx_ble_u16[k]];

			if (r->u16 == a->uuid16[u]) {
				if (r->cat == SW_CAT_TRACKER && a->ts_ms - s->first_seen_ms >= TRACKER_PERSIST_MS)
					s->persistent = 1;
				char det[128];

				snprintf(det, sizeof(det), "BLE ch%u RSSI %d dBm UUID=0x%04x",
					 a->channel, a->rssi_dbm, a->uuid16[u]);
				apply_match_locked(e, s, a->ts_ms, r->cat, r->tier, r->weight, r->id, r->name, det);
			}
		}
	}
	for (int u = 0; u < a->n_uuid128; u++) {
		for (int k = 0; k < e->n_ble_u128; k++) {
			const struct sw_rule *r = &e->rules[e->idx_ble_u128[k]];

			if (memcmp(a->uuid128[u], r->bytes, 16) == 0) {
				char det[128];

				snprintf(det, sizeof(det), "BLE ch%u RSSI %d dBm UUID128",
					 a->channel, a->rssi_dbm);
				apply_match_locked(e, s, a->ts_ms, r->cat, r->tier, r->weight, r->id, r->name, det);
			}
		}
	}

	pthread_mutex_unlock(&e->lock);
}

/* ---- Band-0 WF4 DFS / RDD Radar Pulse Classifier ---------------------------------------------- */

static const char *dfs_classify_pri(uint32_t pri_us)
{
	if (pri_us >= 1400u && pri_us <= 1456u)
		return "FCC Type 0 (1428 us)";
	if (pri_us >= 150u && pri_us <= 230u)
		return "FCC Type 2 / Short PRI";
	if (pri_us >= 231u && pri_us <= 500u)
		return "FCC Type 3 / ETSI T1";
	if (pri_us >= 501u && pri_us <= 1000u)
		return "FCC Type 1 / ETSI T1";
	if (pri_us >= 1001u && pri_us <= 3100u)
		return "FCC Type 1 / ETSI T2";
	return "ETSI Type 2/3 Long PRI";
}

static void dfs_push_event_locked(struct sw_engine *e, const struct sw_dfs_pulse *p,
				  uint32_t pri_us, uint8_t pulse_cnt, uint8_t is_radar,
				  const char *kind)
{
	struct sw_dfs_event *ev = &e->dfs_events[e->dfs_head];

	memset(ev, 0, sizeof(*ev));
	ev->seq = ++e->dfs_event_seq;
	ev->ts_ms = p->wall_ms ? p->wall_ms : sw_wall_ms();
	ev->freq_mhz = p->freq_mhz;
	ev->channel = p->channel;
	ev->rssi_dbm = p->rssi_dbm;
	ev->w0 = p->w0;
	ev->w1 = p->w1;
	ev->pri_us = pri_us;
	ev->width_raw = p->width_raw;
	ev->power_raw = p->power_raw;
	ev->pulse_count = pulse_cnt;
	ev->is_radar = is_radar;
	ev->is_test = p->is_test_pulse;
	snprintf(ev->kind, sizeof(ev->kind), "%s", kind ? kind : "PULSE");
	e->dfs_head = (e->dfs_head + 1) % SW_MAX_DFS_EVENTS;
	if (e->dfs_count < SW_MAX_DFS_EVENTS)
		e->dfs_count++;
}

/* Detect constant-PRI radar pulse trains (FCC Types 0-4 / ETSI Types 1-3: 150..5000 us, >=4 pulses). */
static int dfs_detect_pri_locked(struct sw_engine *e, const struct sw_dfs_pulse *p,
				 uint32_t *out_pri_us, uint8_t *out_cnt)
{
	uint32_t ticks[SW_DFS_PRI_WIN];
	int n = 0;

	/* Collect recent pulses on the same frequency within the last 500 ms. */
	for (int k = 0; k < e->dfs_hist_count; k++) {
		int idx = (e->dfs_hist_head - 1 - k + SW_DFS_PRI_WIN) % SW_DFS_PRI_WIN;
		const struct sw_dfs_hist_entry *h = &e->dfs_hist[idx];

		if (p->ts_ms > h->ts_ms && p->ts_ms - h->ts_ms > 500u)
			break;
		if (h->freq_mhz != p->freq_mhz)
			continue;
		ticks[n++] = h->ts_ticks;
	}
	if (n < 3)
		return 0;

	uint32_t best_pri = 0;
	int best_cnt = 0;

	/* Try candidate PRIs from current pulse to recent predecessors. */
	int cand_max = n < 8 ? n : 8;

	for (int i = 0; i < cand_max; i++) {
		uint32_t dt = (p->ts_ticks - ticks[i]) & 0x03ffffffu;
		uint32_t pri = (uint32_t)(((uint64_t)dt * 2u + 2u) / 5u);	/* 0.4 us / tick */

		if (pri < 150u || pri > 5000u)
			continue;
		uint32_t tol = pri * 3u / 100u;

		if (tol < 15u)
			tol = 15u;

		/* Walk backward from current pulse matching multiples of pri (allow 1 missed pulse). */
		uint32_t anchor = p->ts_ticks;
		int matched = 1;

		for (int j = i; j < n; j++) {
			uint32_t step_ticks = (anchor - ticks[j]) & 0x03ffffffu;
			uint32_t step_us = (uint32_t)(((uint64_t)step_ticks * 2u + 2u) / 5u);

			if (step_us + tol < pri)
				continue;
			if (step_us <= pri + tol) {
				matched++;
				anchor = ticks[j];
			} else if (step_us >= 2u * pri - tol && step_us <= 2u * pri + tol) {
				matched++;
				anchor = ticks[j];
			} else if (step_us > 2u * pri + tol) {
				break;
			}
		}
		if (matched >= 4 && matched > best_cnt) {
			best_cnt = matched;
			best_pri = pri;
		}
	}

	if (best_cnt >= 4) {
		*out_pri_us = best_pri;
		*out_cnt = (uint8_t)(best_cnt > 255 ? 255 : best_cnt);
		return 1;
	}
	return 0;
}

void sw_engine_on_dfs(struct sw_engine *e, const struct sw_dfs_pulse *p)
{
	if (!e || !p)
		return;
	pthread_mutex_lock(&e->lock);
	apply_decay_locked(e, p->ts_ms);

	uint8_t synth_mac[6] = {
		0xdfu, 0x50u,
		(uint8_t)((p->freq_mhz >> 8) & 0xffu),
		(uint8_t)(p->freq_mhz & 0xffu),
		0x00u, p->channel,
	};

	if (p->is_test_pulse) {
		e->st.dfs_test_pulses++;
		dfs_push_event_locked(e, p, 0u, 1u, 0u, "HW_TEST_PULSE");
		char det[128];

		snprintf(det, sizeof(det), "WF4 RDD1->AHB->SYSRAM self-test pulse at %u MHz (ch %u) RSSI=%d dBm",
			 p->freq_mhz, p->channel, p->rssi_dbm);
		record_alert_locked(e, p->ts_ms, synth_mac, 0, SW_BAND_DFS, p->freq_mhz, p->rssi_dbm,
				    SW_CAT_DFS_RADAR, SW_TIER_LOW, 0, 0,
				    "dfs-hw-test", "DFS/RDD Hardware Self-Test Pulse", det, &e->last_gps);
		pthread_mutex_unlock(&e->lock);
		return;
	}

	e->st.dfs_pulses++;

	uint32_t pri_us = 0;
	uint8_t burst_cnt = 1;
	int is_radar = dfs_detect_pri_locked(e, p, &pri_us, &burst_cnt);

	/* Record pulse in sliding PRI window. */
	struct sw_dfs_hist_entry *h = &e->dfs_hist[e->dfs_hist_head];

	h->ts_ms = p->ts_ms;
	h->ts_ticks = p->ts_ticks;
	h->freq_mhz = p->freq_mhz;
	h->width_raw = p->width_raw;
	e->dfs_hist_head = (e->dfs_hist_head + 1) % SW_DFS_PRI_WIN;
	if (e->dfs_hist_count < SW_DFS_PRI_WIN)
		e->dfs_hist_count++;

	if (is_radar) {
		const char *rtype = dfs_classify_pri(pri_us);

		dfs_push_event_locked(e, p, pri_us, burst_cnt, 1u, rtype);
		if (p->ts_ms - e->dfs_last_radar_ms >= 5000u || e->dfs_last_radar_freq != p->freq_mhz) {
			e->st.dfs_radar_events++;
			e->dfs_last_radar_ms = p->ts_ms;
			e->dfs_last_radar_freq = p->freq_mhz;

			struct sw_sighting *s = find_or_alloc_sighting(e, synth_mac, 0, p->ts_ms);

			if (s) {
				s->band = SW_BAND_DFS;
				s->freq_mhz = p->freq_mhz;
				s->channel = p->channel;
				s->rssi_dbm = p->rssi_dbm;
				if (p->rssi_dbm > s->rssi_max)
					s->rssi_max = p->rssi_dbm;
				s->hits++;
				s->last_seen_ms = p->ts_ms;
				if (e->last_gps.valid)
					s->gps = e->last_gps;
				snprintf(s->label, sizeof(s->label), "%s (%uus)", rtype, pri_us);
				char det[128];

				snprintf(det, sizeof(det), "%u MHz (ch %u) %s PRI=%uus x%u RSSI=%d dBm",
					 p->freq_mhz, p->channel, rtype, pri_us, burst_cnt, p->rssi_dbm);
				apply_match_locked(e, s, p->ts_ms, SW_CAT_DFS_RADAR, SW_TIER_HIGH, 4,
						   "dfs-radar-pri", "DFS Radar Burst (WF4 RDD)", det);
			}
		}
	} else {
		dfs_push_event_locked(e, p, 0u, 1u, 0u, "PULSE");
	}

	pthread_mutex_unlock(&e->lock);
}

void sw_engine_tick(struct sw_engine *e, uint64_t now_ms)
{
	pthread_mutex_lock(&e->lock);
	apply_decay_locked(e, now_ms);
	pthread_mutex_unlock(&e->lock);
}

void sw_engine_clear(struct sw_engine *e)
{
	pthread_mutex_lock(&e->lock);
	memset(e->sightings, 0, sizeof(e->sightings));
	hash_rebuild_locked(e);
	memset(e->alerts, 0, sizeof(e->alerts));
	memset(e->probes, 0, sizeof(e->probes));
	e->spam_win_cnt = 0;
	e->spam_mac_cnt = 0;
	e->alert_head = 0;
	e->alert_count = 0;
	e->threat_score = 0;
	e->last_decay_ms = sw_now_ms();
	e->st.threat_score = 0;
	e->st.threat_level = SW_THREAT_CLEAR;
	e->st.total_matches = 0;
	e->st.total_alerts = 0;
	e->st.dfs_pulses = 0;
	e->st.dfs_radar_events = 0;
	e->st.dfs_test_pulses = 0;
	memset(e->st.cat_hits, 0, sizeof(e->st.cat_hits));
	memset(e->dfs_events, 0, sizeof(e->dfs_events));
	memset(e->dfs_hist, 0, sizeof(e->dfs_hist));
	e->dfs_head = 0;
	e->dfs_count = 0;
	e->dfs_hist_head = 0;
	e->dfs_hist_count = 0;
	e->dfs_last_radar_ms = 0;
	e->dfs_last_radar_freq = 0;
	pthread_mutex_unlock(&e->lock);
}

/* ---- Simple Line/JSON Rule Persistence (custom rules + allowlist) ----------------------------- */

static const char *match_kind_name(enum sw_match_kind k)
{
	switch (k) {
	case SW_MATCH_OUI: return "oui";
	case SW_MATCH_MAC: return "mac";
	case SW_MATCH_SSID_PREFIX: return "ssid_prefix";
	case SW_MATCH_SSID_SUB: return "ssid_sub";
	case SW_MATCH_BLE_NAME_SUB: return "ble_name";
	case SW_MATCH_BLE_UUID16: return "ble_uuid16";
	case SW_MATCH_BLE_UUID128: return "ble_uuid128";
	case SW_MATCH_BLE_COMPANY: return "ble_company";
	default: return "oui";
	}
}

static enum sw_match_kind match_kind_parse(const char *s)
{
	if (!s) return SW_MATCH_OUI;
	if (!strcmp(s, "mac")) return SW_MATCH_MAC;
	if (!strcmp(s, "ssid_prefix")) return SW_MATCH_SSID_PREFIX;
	if (!strcmp(s, "ssid_sub")) return SW_MATCH_SSID_SUB;
	if (!strcmp(s, "ble_name")) return SW_MATCH_BLE_NAME_SUB;
	if (!strcmp(s, "ble_uuid16")) return SW_MATCH_BLE_UUID16;
	if (!strcmp(s, "ble_uuid128")) return SW_MATCH_BLE_UUID128;
	if (!strcmp(s, "ble_company")) return SW_MATCH_BLE_COMPANY;
	return SW_MATCH_OUI;
}

static void format_rule_value(const struct sw_rule *r, char *out, size_t cap)
{
	switch (r->kind) {
	case SW_MATCH_OUI:
		snprintf(out, cap, "%02x:%02x:%02x", r->bytes[0], r->bytes[1], r->bytes[2]);
		break;
	case SW_MATCH_MAC:
		sw_mac_str(r->bytes, out);
		break;
	case SW_MATCH_BLE_UUID16:
	case SW_MATCH_BLE_COMPANY:
		snprintf(out, cap, "0x%04x", r->u16);
		break;
	case SW_MATCH_BLE_UUID128:
		snprintf(out, cap,
			 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
			 r->bytes[0], r->bytes[1], r->bytes[2], r->bytes[3],
			 r->bytes[4], r->bytes[5], r->bytes[6], r->bytes[7],
			 r->bytes[8], r->bytes[9], r->bytes[10], r->bytes[11],
			 r->bytes[12], r->bytes[13], r->bytes[14], r->bytes[15]);
		break;
	default:
		snprintf(out, cap, "%s", r->text);
		break;
	}
}

/* Minimal JSON string/int extractor for flat rule/allow objects */
static int j_get_str(const char *obj, const char *key, char *out, size_t cap)
{
	char pat[64];

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	const char *p = strstr(obj, pat);

	if (!p)
		return 0;
	p += strlen(pat);
	while (*p && (*p == ' ' || *p == '\t' || *p == ':'))
		p++;
	if (*p != '"')
		return 0;
	p++;
	size_t o = 0;

	while (*p && *p != '"' && o + 1 < cap) {
		if (*p == '\\' && p[1])
			p++;
		out[o++] = *p++;
	}
	out[o] = '\0';
	return 1;
}

static int j_get_int(const char *obj, const char *key, int def)
{
	char pat[64];

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	const char *p = strstr(obj, pat);

	if (!p)
		return def;
	p += strlen(pat);
	while (*p && (*p == ' ' || *p == '\t' || *p == ':'))
		p++;
	if (*p != '-' && !isdigit((unsigned char)*p))
		return def;
	return atoi(p);
}

static int parse_rule_obj(const char *obj, struct sw_rule *r)
{
	char id[40] = "", name[64] = "", cat[24] = "WATCHLIST", tier[16] = "HIGH";
	char kind_s[24] = "", val[64] = "";

	if (!j_get_str(obj, "kind", kind_s, sizeof(kind_s)) || !j_get_str(obj, "value", val, sizeof(val)))
		return 0;
	j_get_str(obj, "id", id, sizeof(id));
	j_get_str(obj, "name", name, sizeof(name));
	j_get_str(obj, "category", cat, sizeof(cat));
	j_get_str(obj, "tier", tier, sizeof(tier));

	memset(r, 0, sizeof(*r));
	snprintf(r->id, sizeof(r->id), "%s", id[0] ? id : "custom");
	snprintf(r->name, sizeof(r->name), "%s", name[0] ? name : val);
	r->cat = sw_cat_parse(cat);
	r->tier = sw_tier_parse(tier);
	r->weight = j_get_int(obj, "weight", 3);
	if (r->weight < 0) r->weight = 0;
	if (r->weight > 10) r->weight = 10;
	r->kind = match_kind_parse(kind_s);
	r->custom = 1;
	r->enabled = 1;

	if (r->kind == SW_MATCH_OUI) {
		if (sw_parse_hex_bytes(val, r->bytes, 3) != 3)
			return 0;
	} else if (r->kind == SW_MATCH_MAC) {
		if (sw_parse_hex_bytes(val, r->bytes, 6) != 6)
			return 0;
	} else if (r->kind == SW_MATCH_BLE_UUID128) {
		if (sw_parse_hex_bytes(val, r->bytes, 16) != 16)
			return 0;
	} else if (r->kind == SW_MATCH_BLE_UUID16 || r->kind == SW_MATCH_BLE_COMPANY) {
		unsigned long v = strtoul(val, NULL, 16);

		if (v == 0 || v > 0xfffful)
			return 0;
		r->u16 = (uint16_t)v;
	} else {
		if (!val[0])
			return 0;
		snprintf(r->text, sizeof(r->text), "%.*s", (int)sizeof(r->text) - 1, val);
	}
	return 1;
}

int sw_engine_load_rules_file(struct sw_engine *e, const char *path)
{
	if (!path || !path[0])
		return -1;
	FILE *f = fopen(path, "r");

	if (!f)
		return -1;

	char line[512];

	pthread_mutex_lock(&e->lock);
	while (fgets(line, sizeof(line), f)) {
		if (strstr(line, "\"allow\"") || strstr(line, "\"type\":\"allow\"")) {
			char val[48] = "", note[48] = "";

			if (j_get_str(line, "value", val, sizeof(val)) && e->n_allow < SW_MAX_ALLOW) {
				struct sw_allow_entry a = { 0 };
				uint8_t mb[6];
				int mlen = sw_parse_hex_bytes(val, mb, 6);

				if (mlen == 3 || mlen == 6) {
					a.is_mac = 1;
					memcpy(a.mac, mb, (size_t)mlen);
					a.mac_len = mlen;
				} else {
					a.is_mac = 0;
					snprintf(a.text, sizeof(a.text), "%s", val);
				}
				j_get_str(line, "note", note, sizeof(note));
				snprintf(a.note, sizeof(a.note), "%s", note);
				e->allow[e->n_allow++] = a;
			}
		} else if (strstr(line, "\"kind\"")) {
			struct sw_rule r;

			if (parse_rule_obj(line, &r) && e->n_rules < SW_MAX_RULES)
				e->rules[e->n_rules++] = r;
		}
	}
	rebuild_rule_index_locked(e);
	pthread_mutex_unlock(&e->lock);
	fclose(f);
	return 0;
}

static int save_custom_locked(struct sw_engine *e)
{
	if (!e->rules_path[0])
		return 0;
	char tmp[300];

	snprintf(tmp, sizeof(tmp), "%s.tmp", e->rules_path);
	FILE *f = fopen(tmp, "w");

	if (!f)
		return -1;

	char line[512];
	struct sw_sb sb;

	for (int i = 0; i < e->n_rules; i++) {
		const struct sw_rule *r = &e->rules[i];

		if (!r->custom)
			continue;
		char val[64];

		format_rule_value(r, val, sizeof(val));
		sw_sb_init(&sb, line, sizeof(line));
		sw_sb_puts(&sb, "{\"type\":\"rule\",\"id\":");
		sw_sb_put_json_str(&sb, r->id);
		sw_sb_puts(&sb, ",\"name\":");
		sw_sb_put_json_str(&sb, r->name);
		sw_sb_printf(&sb, ",\"category\":\"%s\",\"tier\":\"%s\",\"weight\":%d,\"kind\":\"%s\",\"value\":",
			     sw_cat_name(r->cat), sw_tier_name(r->tier), r->weight, match_kind_name(r->kind));
		sw_sb_put_json_str(&sb, val);
		sw_sb_puts(&sb, "}\n");
		fputs(line, f);
	}
	for (int i = 0; i < e->n_allow; i++) {
		const struct sw_allow_entry *a = &e->allow[i];
		char val[48];

		if (a->is_mac) {
			if (a->mac_len == 3)
				snprintf(val, sizeof(val), "%02x:%02x:%02x", a->mac[0], a->mac[1], a->mac[2]);
			else
				sw_mac_str(a->mac, val);
		} else {
			snprintf(val, sizeof(val), "%s", a->text);
		}
		sw_sb_init(&sb, line, sizeof(line));
		sw_sb_puts(&sb, "{\"type\":\"allow\",\"value\":");
		sw_sb_put_json_str(&sb, val);
		sw_sb_puts(&sb, ",\"note\":");
		sw_sb_put_json_str(&sb, a->note);
		sw_sb_puts(&sb, "}\n");
		fputs(line, f);
	}
	fclose(f);
	return rename(tmp, e->rules_path);
}

int sw_engine_save_custom_rules(struct sw_engine *e)
{
	pthread_mutex_lock(&e->lock);
	int rc = save_custom_locked(e);

	pthread_mutex_unlock(&e->lock);
	return rc;
}

int sw_engine_add_custom_rule(struct sw_engine *e, const struct sw_rule *r)
{
	pthread_mutex_lock(&e->lock);
	if (e->n_rules >= SW_MAX_RULES) {
		pthread_mutex_unlock(&e->lock);
		return -1;
	}
	struct sw_rule nr = *r;

	nr.custom = 1;
	nr.enabled = 1;
	if (!nr.id[0])
		snprintf(nr.id, sizeof(nr.id), "usr-%d", e->n_rules + 1);
	e->rules[e->n_rules++] = nr;
	rebuild_rule_index_locked(e);
	save_custom_locked(e);
	pthread_mutex_unlock(&e->lock);
	return 0;
}

int sw_engine_del_custom_rule(struct sw_engine *e, const char *id)
{
	int found = 0;

	pthread_mutex_lock(&e->lock);
	for (int i = 0; i < e->n_rules; i++) {
		if (e->rules[i].custom && strcmp(e->rules[i].id, id) == 0) {
			memmove(&e->rules[i], &e->rules[i + 1], (size_t)(e->n_rules - i - 1) * sizeof(e->rules[0]));
			e->n_rules--;
			found = 1;
			break;
		}
	}
	if (found) {
		rebuild_rule_index_locked(e);
		save_custom_locked(e);
	}
	pthread_mutex_unlock(&e->lock);
	return found ? 0 : -1;
}

int sw_engine_add_allow(struct sw_engine *e, const struct sw_allow_entry *a)
{
	pthread_mutex_lock(&e->lock);
	if (e->n_allow >= SW_MAX_ALLOW) {
		pthread_mutex_unlock(&e->lock);
		return -1;
	}
	e->allow[e->n_allow++] = *a;
	/* Retroactively mark matching sightings allowlisted */
	for (int i = 0; i < SW_MAX_SIGHTINGS; i++) {
		if (e->sightings[i].used)
			e->sightings[i].allowlisted = is_allowlisted_locked(e, e->sightings[i].mac, e->sightings[i].label);
	}
	save_custom_locked(e);
	pthread_mutex_unlock(&e->lock);
	return 0;
}

int sw_engine_del_allow(struct sw_engine *e, int idx)
{
	pthread_mutex_lock(&e->lock);
	if (idx < 0 || idx >= e->n_allow) {
		pthread_mutex_unlock(&e->lock);
		return -1;
	}
	memmove(&e->allow[idx], &e->allow[idx + 1], (size_t)(e->n_allow - idx - 1) * sizeof(e->allow[0]));
	e->n_allow--;
	for (int i = 0; i < SW_MAX_SIGHTINGS; i++) {
		if (e->sightings[i].used)
			e->sightings[i].allowlisted = is_allowlisted_locked(e, e->sightings[i].mac, e->sightings[i].label);
	}
	save_custom_locked(e);
	pthread_mutex_unlock(&e->lock);
	return 0;
}

void sw_engine_init(struct sw_engine *e, const char *rules_path)
{
	memset(e, 0, sizeof(*e));
	pthread_mutex_init(&e->lock, NULL);
	atomic_store(&e->dfs_rssi_dbm, -128);
	atomic_store(&e->dfs_req_freq, -1);
	e->last_decay_ms = sw_now_ms();
	if (rules_path && rules_path[0])
		snprintf(e->rules_path, sizeof(e->rules_path), "%s", rules_path);
	load_builtin_rules(e);
	hash_rebuild_locked(e);
	rebuild_rule_index_locked(e);
	if (e->rules_path[0])
		sw_engine_load_rules_file(e, e->rules_path);
}

void sw_engine_destroy(struct sw_engine *e)
{
	pthread_mutex_destroy(&e->lock);
}

/* ---- JSON Serializers ------------------------------------------------------------------------- */

void sw_json_status(struct sw_engine *e, struct sw_sb *sb, const char *listen_str,
		    const char *wifi_src, const char *ble_dev, const char *dfs_dev, int sse_clients)
{
	pthread_mutex_lock(&e->lock);
	apply_decay_locked(e, sw_now_ms());

	int active = 0, matched = 0;

	for (int i = 0; i < SW_MAX_SIGHTINGS; i++) {
		if (!e->sightings[i].used)
			continue;
		active++;
		if (e->sightings[i].cat != SW_CAT_NONE && !e->sightings[i].allowlisted)
			matched++;
	}
	int wc = atomic_load(&e->wifi_connected);
	int bc = atomic_load(&e->ble_connected);
	int dc = atomic_load(&e->dfs_connected);
	int dfreq = atomic_load(&e->dfs_freq_mhz);
	int dtfreq = atomic_load(&e->dfs_target_freq_mhz);
	int drssi = atomic_load(&e->dfs_rssi_dbm);
	unsigned int dhops = atomic_load(&e->dfs_hops);

	sw_sb_puts(sb, "{\"state\":\"running\",\"listen\":");
	sw_sb_put_json_str(sb, listen_str ? listen_str : "");
	sw_sb_puts(sb, ",\"wifi_source\":");
	sw_sb_put_json_str(sb, wifi_src ? wifi_src : "");
	sw_sb_puts(sb, ",\"ble_device\":");
	sw_sb_put_json_str(sb, ble_dev ? ble_dev : "");
	sw_sb_puts(sb, ",\"ble_version\":");
	sw_sb_put_json_str(sb, e->ble_version);
	sw_sb_puts(sb, ",\"dfs_device\":");
	sw_sb_put_json_str(sb, dfs_dev ? dfs_dev : "");
	sw_sb_printf(sb,
		     ",\"wifi_connected\":%s,\"ble_connected\":%s,\"dfs_connected\":%s,\"sse_clients\":%d,"
		     "\"dfs_freq_mhz\":%d,\"dfs_target_freq_mhz\":%d,\"dfs_rssi_dbm\":%d,\"dfs_hops\":%u,"
		     "\"dfs_pulses\":%llu,\"dfs_radar_events\":%llu,\"dfs_test_pulses\":%llu,"
		     "\"threat_score\":%d,\"threat_level\":\"%s\","
		     "\"wifi_frames\":%llu,\"wifi_2g\":%llu,\"wifi_5g\":%llu,\"wifi_6g\":%llu,"
		     "\"ble_advs\":%llu,\"matches\":%llu,\"alerts\":%llu,"
		     "\"spam_suppressed\":%llu,\"deauth_frames\":%llu,\"rid_decoded\":%llu,"
		     "\"active_sightings\":%d,\"matched_sightings\":%d,\"rules_count\":%d,\"allow_count\":%d,"
		     "\"categories\":{",
		     wc ? "true" : "false", bc ? "true" : "false", dc ? "true" : "false", sse_clients,
		     dfreq, dtfreq, drssi, dhops,
		     (unsigned long long)e->st.dfs_pulses,
		     (unsigned long long)e->st.dfs_radar_events,
		     (unsigned long long)e->st.dfs_test_pulses,
		     e->threat_score, sw_threat_name(score_to_level(e->threat_score)),
		     (unsigned long long)e->st.wifi_frames,
		     (unsigned long long)e->st.wifi_2g,
		     (unsigned long long)e->st.wifi_5g,
		     (unsigned long long)e->st.wifi_6g,
		     (unsigned long long)e->st.ble_advs,
		     (unsigned long long)e->st.total_matches,
		     (unsigned long long)e->st.total_alerts,
		     (unsigned long long)e->st.spam_suppressed,
		     (unsigned long long)e->st.deauth_frames,
		     (unsigned long long)e->st.rid_decoded,
		     active, matched, e->n_rules, e->n_allow);

	for (int c = 1; c < SW_CAT_COUNT; c++) {
		if (c > 1)
			sw_sb_puts(sb, ",");
		sw_sb_printf(sb, "\"%s\":%llu", sw_cat_name((enum sw_cat)c),
			     (unsigned long long)e->st.cat_hits[c]);
	}
	sw_sb_puts(sb, "},\"gps\":");
	if (e->last_gps.valid)
		sw_sb_printf(sb, "{\"valid\":true,\"lat\":%.6f,\"lon\":%.6f,\"alt_m\":%.1f}",
			     e->last_gps.lat, e->last_gps.lon, e->last_gps.alt_m);
	else
		sw_sb_puts(sb, "{\"valid\":false}");
	sw_sb_puts(sb, "}");
	pthread_mutex_unlock(&e->lock);
}

void sw_json_sightings(struct sw_engine *e, struct sw_sb *sb, int matches_only)
{
	uint64_t now = sw_now_ms();

	pthread_mutex_lock(&e->lock);
	sw_sb_puts(sb, "{\"sightings\":[");
	int first = 1;

	for (int i = 0; i < SW_MAX_SIGHTINGS; i++) {
		const struct sw_sighting *s = &e->sightings[i];

		if (!s->used)
			continue;
		if (matches_only && s->cat == SW_CAT_NONE)
			continue;
		char mac[18];

		sw_mac_str(s->mac, mac);
		if (!first)
			sw_sb_puts(sb, ",");
		first = 0;
		double age_s = now >= s->last_seen_ms ? (double)(now - s->last_seen_ms) / 1000.0 : 0.0;
		double dur_s = s->last_seen_ms >= s->first_seen_ms ?
			       (double)(s->last_seen_ms - s->first_seen_ms) / 1000.0 : 0.0;

		sw_sb_printf(sb,
			     "{\"mac\":\"%s\",\"radio\":\"%s\",\"band\":\"%s\","
			     "\"freq_mhz\":%u,\"channel\":%u,\"rssi\":%d,\"rssi_max\":%d,"
			     "\"hits\":%u,\"age_s\":%.1f,\"duration_s\":%.1f,"
			     "\"category\":\"%s\",\"tier\":\"%s\",\"weight\":%d,"
			     "\"allowlisted\":%s,\"persistent\":%s,\"label\":",
			     mac, s->band == SW_BAND_DFS ? "DFS" : (s->is_ble ? "BLE" : "Wi-Fi"),
			     sw_band_name(s->band),
			     s->freq_mhz, s->channel, s->rssi_dbm, s->rssi_max,
			     s->hits, age_s, dur_s,
			     sw_cat_name(s->cat), sw_tier_name(s->tier), s->weight,
			     s->allowlisted ? "true" : "false", s->persistent ? "true" : "false");
		sw_sb_put_json_str(sb, s->label);
		sw_sb_puts(sb, ",\"rule_id\":");
		sw_sb_put_json_str(sb, s->rule_id);
		sw_sb_puts(sb, ",\"rule_name\":");
		sw_sb_put_json_str(sb, s->rule_name);
		if (s->rid.valid) {
			sw_sb_puts(sb, ",\"rid\":{\"transport\":");
			sw_sb_put_json_str(sb, s->rid.transport);
			sw_sb_puts(sb, ",\"uas_id\":");
			sw_sb_put_json_str(sb, s->rid.uas_id);
			sw_sb_puts(sb, ",\"operator_id\":");
			sw_sb_put_json_str(sb, s->rid.operator_id);
			if (s->rid.has_loc)
				sw_sb_printf(sb, ",\"lat\":%.6f,\"lon\":%.6f,\"alt_m\":%.1f,\"speed_ms\":%.1f,\"heading\":%.0f",
					     s->rid.lat, s->rid.lon, s->rid.alt_m, s->rid.speed_ms, s->rid.heading_deg);
			if (s->rid.has_pilot)
				sw_sb_printf(sb, ",\"pilot_lat\":%.6f,\"pilot_lon\":%.6f",
					     s->rid.pilot_lat, s->rid.pilot_lon);
			sw_sb_puts(sb, "}");
		}
		if (s->gps.valid)
			sw_sb_printf(sb, ",\"gps\":{\"lat\":%.6f,\"lon\":%.6f}", s->gps.lat, s->gps.lon);
		sw_sb_puts(sb, "}");
	}
	sw_sb_puts(sb, "]}");
	pthread_mutex_unlock(&e->lock);
}

void sw_json_alerts(struct sw_engine *e, struct sw_sb *sb, uint64_t since_seq)
{
	pthread_mutex_lock(&e->lock);
	sw_sb_puts(sb, "{\"alerts\":[");
	int start = (e->alert_head - e->alert_count + SW_MAX_ALERTS) % SW_MAX_ALERTS;
	int first = 1;

	for (int k = 0; k < e->alert_count; k++) {
		const struct sw_alert *a = &e->alerts[(start + k) % SW_MAX_ALERTS];

		if (a->seq <= since_seq)
			continue;
		char mac[18];

		sw_mac_str(a->mac, mac);
		if (!first)
			sw_sb_puts(sb, ",");
		first = 0;
		sw_sb_printf(sb,
			     "{\"seq\":%llu,\"ts_ms\":%llu,\"mac\":\"%s\",\"radio\":\"%s\","
			     "\"band\":\"%s\",\"freq_mhz\":%u,\"rssi\":%d,"
			     "\"category\":\"%s\",\"tier\":\"%s\",\"weight\":%d,\"score\":%d,"
			     "\"rule_id\":",
			     (unsigned long long)a->seq, (unsigned long long)a->ts_ms,
			     mac, a->band == SW_BAND_DFS ? "DFS" : (a->is_ble ? "BLE" : "Wi-Fi"),
			     sw_band_name(a->band),
			     a->freq_mhz, a->rssi_dbm,
			     sw_cat_name(a->cat), sw_tier_name(a->tier), a->weight, a->score_after);
		sw_sb_put_json_str(sb, a->rule_id);
		sw_sb_puts(sb, ",\"rule_name\":");
		sw_sb_put_json_str(sb, a->rule_name);
		sw_sb_puts(sb, ",\"detail\":");
		sw_sb_put_json_str(sb, a->detail);
		sw_sb_puts(sb, "}");
	}
	sw_sb_puts(sb, "]}");
	pthread_mutex_unlock(&e->lock);
}

void sw_json_rules(struct sw_engine *e, struct sw_sb *sb)
{
	pthread_mutex_lock(&e->lock);
	sw_sb_puts(sb, "{\"rules\":[");
	for (int i = 0; i < e->n_rules; i++) {
		const struct sw_rule *r = &e->rules[i];
		char val[64];

		format_rule_value(r, val, sizeof(val));
		if (i > 0)
			sw_sb_puts(sb, ",");
		sw_sb_puts(sb, "{\"id\":");
		sw_sb_put_json_str(sb, r->id);
		sw_sb_puts(sb, ",\"name\":");
		sw_sb_put_json_str(sb, r->name);
		sw_sb_printf(sb, ",\"category\":\"%s\",\"tier\":\"%s\",\"weight\":%d,\"kind\":\"%s\",\"value\":",
			     sw_cat_name(r->cat), sw_tier_name(r->tier), r->weight, match_kind_name(r->kind));
		sw_sb_put_json_str(sb, val);
		sw_sb_printf(sb, ",\"custom\":%s,\"enabled\":%s}",
			     r->custom ? "true" : "false", r->enabled ? "true" : "false");
	}
	sw_sb_puts(sb, "],\"allowlist\":[");
	for (int i = 0; i < e->n_allow; i++) {
		const struct sw_allow_entry *a = &e->allow[i];
		char val[48];

		if (a->is_mac) {
			if (a->mac_len == 3)
				snprintf(val, sizeof(val), "%02x:%02x:%02x", a->mac[0], a->mac[1], a->mac[2]);
			else
				sw_mac_str(a->mac, val);
		} else {
			snprintf(val, sizeof(val), "%s", a->text);
		}
		if (i > 0)
			sw_sb_puts(sb, ",");
		sw_sb_printf(sb, "{\"idx\":%d,\"value\":", i);
		sw_sb_put_json_str(sb, val);
		sw_sb_puts(sb, ",\"note\":");
		sw_sb_put_json_str(sb, a->note);
		sw_sb_puts(sb, "}");
	}
	sw_sb_puts(sb, "]}");
	pthread_mutex_unlock(&e->lock);
}

void sw_json_dfs(struct sw_engine *e, struct sw_sb *sb, uint64_t since_seq)
{
	pthread_mutex_lock(&e->lock);
	int dc = atomic_load(&e->dfs_connected);
	int dfreq = atomic_load(&e->dfs_freq_mhz);
	int dtfreq = atomic_load(&e->dfs_target_freq_mhz);
	int drssi = atomic_load(&e->dfs_rssi_dbm);
	unsigned int dhops = atomic_load(&e->dfs_hops);

	sw_sb_printf(sb,
		     "{\"connected\":%s,\"freq_mhz\":%d,\"target_freq_mhz\":%d,"
		     "\"rssi_dbm\":%d,\"hops\":%u,"
		     "\"pulses\":%llu,\"radar_events\":%llu,\"test_pulses\":%llu,\"events\":[",
		     dc ? "true" : "false", dfreq, dtfreq, drssi, dhops,
		     (unsigned long long)e->st.dfs_pulses,
		     (unsigned long long)e->st.dfs_radar_events,
		     (unsigned long long)e->st.dfs_test_pulses);

	int start = (e->dfs_head - e->dfs_count + SW_MAX_DFS_EVENTS) % SW_MAX_DFS_EVENTS;
	int first = 1;

	for (int k = 0; k < e->dfs_count; k++) {
		const struct sw_dfs_event *ev = &e->dfs_events[(start + k) % SW_MAX_DFS_EVENTS];

		if (ev->seq <= since_seq)
			continue;
		if (!first)
			sw_sb_puts(sb, ",");
		first = 0;
		sw_sb_printf(sb,
			     "{\"seq\":%llu,\"ts_ms\":%llu,\"freq_mhz\":%u,\"channel\":%u,"
			     "\"rssi\":%d,\"w0\":\"0x%08x\",\"w1\":\"0x%08x\","
			     "\"pri_us\":%u,\"width_raw\":%u,\"power_raw\":%u,"
			     "\"pulse_count\":%u,\"is_radar\":%s,\"is_test\":%s,\"kind\":",
			     (unsigned long long)ev->seq, (unsigned long long)ev->ts_ms,
			     ev->freq_mhz, ev->channel, ev->rssi_dbm,
			     ev->w0, ev->w1, ev->pri_us, ev->width_raw, ev->power_raw,
			     ev->pulse_count,
			     ev->is_radar ? "true" : "false",
			     ev->is_test ? "true" : "false");
		sw_sb_put_json_str(sb, ev->kind);
		sw_sb_puts(sb, "}");
	}
	sw_sb_puts(sb, "]}");
	pthread_mutex_unlock(&e->lock);
}
