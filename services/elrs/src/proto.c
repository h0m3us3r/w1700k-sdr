// SPDX-License-Identifier: MIT
/* ExpressLRS 2.4 GHz protocol engine (elrs.h):
 *   - Air rate table (F1000..L50)
 *   - Exact LCG FHSS generator (3 blocks x 80 channels = 240 hops, sync channel 40 at block start)
 *   - Exact CRC14 (poly 0x2E13) and O(1) affine initializer solver
 *   - 32k (and 128k with 2-bit top ambiguity) FHSS seed search
 *   - Per-link ELRS 3.x and 4.x state machine, uplink/downlink dispatch, SYNC/RC/LINKSTATS decode
 *   - StubbornReceiver telemetry reassembly with packageIndex deduplication
 *   - CRSF (CRC8 poly 0xD5) and MAVLink v1/v2 frame parsers
 *   - JSON event emitter for SSE and JSONL recording
 */
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "elrs.h"

/* ExpressLRS 2.4 GHz air rate table. */
const struct elrs_rate_info elrs_rates[ELRS_RATE_COUNT] = {
	[ELRS_RATE_F1000] = { "F1000", ELRS_MODEM_FLRC, 0, 0, 32, 1000,  8,  2, 128, 389,   1, 0, 4 },
	[ELRS_RATE_F500]  = { "F500",  ELRS_MODEM_FLRC, 0, 0, 32, 2000,  8,  2, 128, 389,   1, 1, 5 },
	[ELRS_RATE_D500]  = { "D500",  ELRS_MODEM_FLRC, 0, 0, 32, 1000,  8,  2, 128, 389,   2, 2, 6 },
	[ELRS_RATE_D250]  = { "D250",  ELRS_MODEM_FLRC, 0, 0, 32, 1000,  8,  2, 128, 389,   4, 3, 7 },
	[ELRS_RATE_L500]  = { "L500",  ELRS_MODEM_LORA, 5, 6, 12, 2000,  8,  4, 128, 1507,  1, 4, 8 },
	[ELRS_RATE_L333]  = { "L333",  ELRS_MODEM_LORA, 5, 8, 12, 3003,  13, 4, 128, 2374,  1, 5, 9 },
	[ELRS_RATE_L250]  = { "L250",  ELRS_MODEM_LORA, 6, 8, 14, 4000,  8,  4, 64,  3300,  1, 6, 10 },
	[ELRS_RATE_L150]  = { "L150",  ELRS_MODEM_LORA, 7, 8, 12, 6666,  8,  4, 32,  5871,  1, 7, 11 },
	[ELRS_RATE_L100]  = { "L100",  ELRS_MODEM_LORA, 7, 8, 12, 10000, 13, 4, 32,  7605,  1, 8, 12 },
	[ELRS_RATE_L50]   = { "L50",   ELRS_MODEM_LORA, 8, 8, 12, 20000, 8,  2, 16,  10798, 1, 9, 13 },
	[ELRS_RATE_K1000] = { "K1000", ELRS_MODEM_GFSK, 0, 0, 16, 1000,  8,  2, 128, 480,   1, -1, 9 },
	[ELRS_RATE_DK500] = { "DK500", ELRS_MODEM_GFSK, 0, 0, 16, 1000,  8,  2, 128, 480,   2, 14, 10 },
	[ELRS_RATE_DK250] = { "DK250", ELRS_MODEM_GFSK, 0, 0, 16, 1000,  8,  2, 128, 480,   4, -1, 11 },
};

static const int tlm_ratio_table[8] = { 0, 128, 64, 32, 16, 8, 4, 2 };

/* ---- exact FHSS LCG sequence generator -------------------------------------------------------- */

static inline uint32_t elrs_rng_next(uint32_t *seed)
{
	*seed = (*seed * 214013u + 2531011u) & 0x7fffffffu;
	return (*seed >> 16) & 0x7fffu;
}

static inline uint32_t elrs_rng_n(uint32_t *seed, uint32_t max)
{
	return elrs_rng_next(seed) % max;
}

/* ExpressLRS FHSSrandomiseFHSSsequence: 3 blocks of 80 channels = 240 entries.
 * Position 0 of every block is always sync_ch (41 for ELRS 3.x, 40 for ELRS 4.x);
 * the remaining 79 entries of each block undergo Fisher-Yates shuffle using rng() % 79. */
void elrs_fhss_generate_ver(uint32_t seed, int version, uint8_t seq[ELRS_FHSS_LEN])
{
	uint32_t s = seed & 0x7fffffffu;
	uint8_t sync_ch = (version == 3) ? ELRS_SYNC_CH_V3 : ELRS_SYNC_CH;

	for (int blk = 0; blk < 3; blk++) {
		uint8_t *b = seq + blk * ELRS_BLOCK_LEN;

		b[0] = sync_ch;
		for (int m = 1; m < sync_ch; m++)
			b[m] = (uint8_t)m;
		b[sync_ch] = 0;
		for (int m = sync_ch + 1; m < ELRS_BLOCK_LEN; m++)
			b[m] = (uint8_t)m;
	}
	for (int blk = 0; blk < 3; blk++) {
		uint8_t *b = seq + blk * ELRS_BLOCK_LEN;

		for (int i = 1; i < ELRS_BLOCK_LEN; i++) {
			int r = (int)elrs_rng_n(&s, ELRS_BLOCK_LEN - 1) + 1;
			uint8_t tmp = b[i];

			b[i] = b[r];
			b[r] = tmp;
		}
	}
}

void elrs_fhss_generate(uint32_t seed, uint8_t seq[ELRS_FHSS_LEN])
{
	elrs_fhss_generate_ver(seed, 4, seq);
}

/* ---- exact CRC14 (poly 0x2E57), CRC16 (poly 0x3D65), and affine initializer solvers ----------- */

#define ELRS_CRC14_POLY 0x2E57u
#define ELRS_CRC14_MASK 0x3FFFu
#define ELRS_CRC16_POLY 0x3D65u

uint16_t elrs_crc14_calc(const uint8_t *data, size_t len, uint16_t init)
{
	uint16_t crc = init & ELRS_CRC14_MASK;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint16_t)((uint16_t)data[i] << 6);
		for (int b = 0; b < 8; b++) {
			if (crc & 0x2000u)
				crc = (uint16_t)(((crc << 1) ^ ELRS_CRC14_POLY) & ELRS_CRC14_MASK);
			else
				crc = (uint16_t)((crc << 1) & ELRS_CRC14_MASK);
		}
	}
	return crc & ELRS_CRC14_MASK;
}

/* Recover the unique 14-bit CRC initializer that makes OTA4 `pkt` (length 8) CRC14-valid.
 * Because CRC14(M, init) = CRC14(M, 0) ^ T^L(init) over GF(2)^14 where T is multiplication by x
 * mod (x^14 + 0x2E57) and 0x2E57 is odd, T is invertible: step backwards 8*(len-1) bits. */
uint16_t elrs_crc14_recover_init(const uint8_t *pkt, int len)
{
	uint8_t work[13];

	if (len < 2 || len > 13)
		return 0;
	memcpy(work, pkt, (size_t)len);
	uint16_t rx_crc = (uint16_t)(((uint16_t)(work[0] >> 2) << 8) | work[len - 1]);

	work[0] &= 0x03u;
	uint16_t zero_crc = elrs_crc14_calc(work, (size_t)(len - 1), 0);
	uint16_t x = (uint16_t)((rx_crc ^ zero_crc) & ELRS_CRC14_MASK);
	int bits = (len - 1) * 8;

	for (int i = 0; i < bits; i++) {
		if (x & 1u)
			x = (uint16_t)(((x ^ ELRS_CRC14_POLY) >> 1) | 0x2000u);
		else
			x = (uint16_t)(x >> 1);
	}
	return x & ELRS_CRC14_MASK;
}

/* ExpressLRS OTA8 CRC-16 (poly 0x3D65) over bytes[0..len-1]. */
uint16_t elrs_crc16_calc(const uint8_t *data, size_t len, uint16_t init)
{
	uint16_t crc = init;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint16_t)((uint16_t)data[i] << 8);
		for (int b = 0; b < 8; b++) {
			if (crc & 0x8000u)
				crc = (uint16_t)((crc << 1) ^ ELRS_CRC16_POLY);
			else
				crc = (uint16_t)(crc << 1);
		}
	}
	return crc;
}

/* Recover the unique 16-bit CRC initializer that makes OTA8 `pkt` (13 bytes, LE CRC at 11..12) valid. */
uint16_t elrs_crc16_recover_init(const uint8_t *pkt, int len)
{
	if (len < 3 || len > 13)
		return 0;
	int data_len = len - 2;
	uint16_t rx_crc = (uint16_t)((uint16_t)pkt[data_len] | ((uint16_t)pkt[data_len + 1] << 8));
	uint16_t zero_crc = elrs_crc16_calc(pkt, (size_t)data_len, 0);
	uint16_t x = (uint16_t)(rx_crc ^ zero_crc);
	int bits = data_len * 8;

	for (int i = 0; i < bits; i++) {
		if (x & 1u)
			x = (uint16_t)(((x ^ ELRS_CRC16_POLY) >> 1) | 0x8000u);
		else
			x = (uint16_t)(x >> 1);
	}
	return x;
}

/* CRSF CRC8 (DVB-S2 polynomial 0xD5). */
uint8_t elrs_crsf_crc8(const uint8_t *data, size_t len)
{
	uint8_t crc = 0;

	for (size_t i = 0; i < len; i++) {
		crc ^= data[i];
		for (int b = 0; b < 8; b++)
			crc = (crc & 0x80u) ? (uint8_t)((crc << 1) ^ 0xD5u) : (uint8_t)(crc << 1);
	}
	return crc;
}

/* ---- 32k (or 128k) FHSS seed search ----------------------------------------------------------- */

/* Search candidate seeds matching `obs[0..n_obs-1]`.
 * Seed format: ((UID[2] & 0x7F) << 24) | (UID[3] << 16) | (UID[4] << 8) | (UID[5] ^ version).
 * When `gemini` is non-zero, channels match modulo 40 (ch and (ch+40)%80 are transmitted together).
 * When `fixed_phase >= 0`, only that exact starting phase for obs[0] is tested. */
static int seed_search_internal(uint8_t uid4, uint8_t uid5, int version, int known_uid4_top2, int known_uid3,
				uint8_t uid3_val, int gemini, int fixed_phase,
				const struct elrs_hop_obs *obs, int n_obs,
				uint32_t *out_seed, int *out_phase)
{
	int matches = 0;
	uint32_t found_seed = 0;
	int found_phase = 0;

	if (n_obs < 2)
		return 0;

	int top_lo = known_uid4_top2 ? ((uid4 >> 6) & 3) : 0;
	int top_hi = known_uid4_top2 ? top_lo : 3;
	uint8_t u4_low6 = uid4 & 0x3Fu;
	uint8_t u5_xor = (uint8_t)(uid5 ^ (uint8_t)version);
	uint8_t sync_ch = (version == 3) ? ELRS_SYNC_CH_V3 : ELRS_SYNC_CH;

	int u3_lo = known_uid3 ? uid3_val : 0;
	int u3_hi = known_uid3 ? uid3_val : 255;

	/* Normalize deltas modulo 240. */
	int deltas[32];
	uint8_t obs_ch[32];
	int count = n_obs > 32 ? 32 : n_obs;
	int sync_obs = -1;

	for (int i = 0; i < count; i++) {
		int d = obs[i].hop_delta % ELRS_FHSS_LEN;

		if (d < 0)
			d += ELRS_FHSS_LEN;
		deltas[i] = d;
		obs_ch[i] = gemini ? (uint8_t)(obs[i].channel % ELRS_SYNC_CH) : obs[i].channel;
		if (!gemini && obs[i].channel == sync_ch && sync_obs < 0)
			sync_obs = i;
	}

	uint8_t seq[ELRS_FHSS_LEN];

	for (int top2 = top_lo; top2 <= top_hi; top2++) {
		uint32_t low16 = ((uint32_t)((top2 << 6) | u4_low6) << 8) | u5_xor;

		for (int u2 = 0; u2 < 128; u2++) {
			for (int u3 = u3_lo; u3 <= u3_hi; u3++) {
				uint32_t seed = ((uint32_t)u2 << 24) | ((uint32_t)u3 << 16) | low16;

				elrs_fhss_generate_ver(seed, version, seq);

				if (fixed_phase >= 0) {
					int p0 = fixed_phase % ELRS_FHSS_LEN;
					int ok = 1;

					for (int i = 0; i < count; i++) {
						int idx = p0 + deltas[i];

						if (idx >= ELRS_FHSS_LEN)
							idx -= ELRS_FHSS_LEN;
						uint8_t c = gemini ? (uint8_t)(seq[idx] % ELRS_SYNC_CH)
								   : seq[idx];

						if (c != obs_ch[i]) {
							ok = 0;
							break;
						}
					}
					if (ok) {
						if (!matches) {
							found_seed = seed;
							found_phase = p0;
						}
						matches++;
						if (matches >= 2)
							goto done;
					}
					continue;
				}

				/* Each block of 80 contains every channel once (or twice mod 40 for Gemini). */
				for (int blk = 0; blk < 3; blk++) {
					int cands[2];
					int n_cands = 0;

					if (sync_obs >= 0) {
						/* Sync channel is always at index blk*80. */
						int sp = blk * ELRS_BLOCK_LEN - deltas[sync_obs];

						if (sp < 0)
							sp += ELRS_FHSS_LEN;
						cands[n_cands++] = sp;
					} else {
						int base = blk * ELRS_BLOCK_LEN;

						for (int k = 0; k < ELRS_BLOCK_LEN; k++) {
							uint8_t c = gemini ? (uint8_t)(seq[base + k] % ELRS_SYNC_CH)
									   : seq[base + k];

							if (c == obs_ch[0]) {
								cands[n_cands++] = base + k;
								if (!gemini || n_cands == 2)
									break;
							}
						}
					}

					for (int ci = 0; ci < n_cands; ci++) {
						int p0 = cands[ci];
						int ok = 1;

						for (int i = 0; i < count; i++) {
							int idx = p0 + deltas[i];

							if (idx >= ELRS_FHSS_LEN)
								idx -= ELRS_FHSS_LEN;
							uint8_t c = gemini ? (uint8_t)(seq[idx] % ELRS_SYNC_CH)
									   : seq[idx];

							if (c != obs_ch[i]) {
								ok = 0;
								break;
							}
						}
						if (ok) {
							if (!matches) {
								found_seed = seed;
								found_phase = p0;
							}
							matches++;
							if (matches >= 2)
								goto done;
						}
					}
				}
			}
		}
	}

done:
	if (matches > 0) {
		if (out_seed)
			*out_seed = found_seed;
		if (out_phase)
			*out_phase = found_phase;
	}
	return matches;
}

int elrs_seed_search_ex(uint8_t uid4, uint8_t uid5, int version, int known_uid4_top2, int known_uid3,
			uint8_t uid3_val, int gemini, const struct elrs_hop_obs *obs, int n_obs,
			uint32_t *out_seed, int *out_phase)
{
	return seed_search_internal(uid4, uid5, version, known_uid4_top2, known_uid3, uid3_val,
				    gemini, -1, obs, n_obs, out_seed, out_phase);
}

int elrs_seed_search(uint8_t uid4, uint8_t uid5, int version, int known_uid4_top2, int known_uid3,
		     uint8_t uid3_val, const struct elrs_hop_obs *obs, int n_obs,
		     uint32_t *out_seed, int *out_phase)
{
	return elrs_seed_search_ex(uid4, uid5, version, known_uid4_top2, known_uid3, uid3_val,
				   0, obs, n_obs, out_seed, out_phase);
}

/* ---- link tracker, StubbornReceiver, CRSF/MAVLink, JSON emitter ------------------------------- */

#define MAX_LINKS 64
#define MAX_CANDS 32
#define MAX_HOPS 16
#define REASM_MAX 288
#define LINK_EXPIRE_S 15.0

enum link_state {
	LINK_FREE = 0,
	LINK_DISCOVERING,
	LINK_SEED_SEARCH,
	LINK_LOCKED
};

#define STUBBORN_PEND_MAX 6

struct stubborn_pend {
	int used;
	uint8_t pkg_idx;
	uint8_t data[16];
	int data_len;
	int is_ota8;
};

struct stubborn_rx {
	uint8_t buf[REASM_MAX];
	int len;
	int xfer_rem;			/* -1 = raw/CRSF stream, >= 0 = remaining bytes in 3.x [0x10,cnt] MAVLink xfer */
	uint8_t last_pkg;
	uint8_t expect_pkg;
	uint8_t last_chunk[16];
	int last_chunk_len;
	int has_last;
	int active;
	struct stubborn_pend pend[STUBBORN_PEND_MAX];
};

struct elrs_link {
	enum link_state state;
	uint32_t gen;
	int searching;
	int version;			/* 3 or 4 */
	int modem;			/* ELRS_MODEM_LORA or ELRS_MODEM_FLRC */
	int rate_id;
	int rate_confirmed;		/* 1 once SYNC confirmed air rate (distinguishes F1000/F500/D500/D250) */
	uint16_t crc_init;		/* 14-bit (OTA4) or 16-bit (OTA8) base CRC initializer */
	uint16_t crc_mask;		/* 0x3FFF (OTA4) or 0xFFFF (OTA8) */
	uint8_t uid4, uid5;		/* UID[4..5] (uid5 is effective CRC UID5) */
	uint8_t uid5_tx;		/* un-XORed UID[5] from SYNC (for ModelMatch FHSS seed) */
	uint8_t uid3;
	int has_uid4_top2, has_uid3, has_uid5_tx;
	int gemini_mode;
	int ota_protocol;		/* 0 = CRSF, 1 = MAVLink */
	int tlm_denom;			/* 0 = off, else 2..128 */
	int switch_mode;
	int armed;
	int priority;

	/* FHSS lock state */
	uint32_t seed;
	uint32_t flrc_sync_word;
	int version_confirmed;
	int has_seed;
	uint8_t fhss_seq[ELRS_FHSS_LEN];
	int fhss_phase;			/* phase at base_sample / last_hop_sample */
	int64_t base_sample;		/* capture sample of hop obs[0] */
	int64_t last_sample;
	int64_t last_tx_sample;
	int64_t last_rc_emit_sample;
	int last_tx_channel;
	int has_dl;
	int dl_grid_locked;
	int obs_tlm_denom;		/* learned actual DL slot period (2..128) */
	int dl_grid_hits;
	int64_t last_dl_sample;
	int64_t dl_probe_until;
	int64_t last_weak_sched_sample;
	uint8_t last_nonce;
	int has_nonce;

	/* Hop observations before lock */
	struct elrs_hop_obs hops[MAX_HOPS];
	int n_hops;
	int search_tried_hops;
	int has_hop_anchor;
	int64_t hop_anchor_sample;
	int64_t last_hop_sample;
	int hop_anchor_idx;
	int has_sync_phase;
	int sync_phase_at_hop0;		/* exact FHSS index of hops[0] when SYNC was seen */

	/* Latest metrics */
	int last_channel;
	float last_rssi_dbm, last_snr_db;
	int link_uplink_rssi1, link_uplink_rssi2, link_uplink_lq, link_uplink_snr;
	int has_linkstats;
	uint64_t pkt_count, tlm_count, crsf_count, mavlink_count;

	/* StubbornReceiver reassembly */
	struct stubborn_rx rx;
};

/* Unclassified discovery packets (used to resolve 3.x constant init vs 4.x init^nonce). */
struct disc_cand {
	int used;
	int rate_id;
	uint16_t init_val;
	uint16_t crc_mask;
	int gemini;
	int channel;
	int64_t sample;
	uint8_t bytes[13];
	int len;
	/* For 4.x nonce disambiguation: bitmask of valid nonce_0 values (256 bits). */
	uint64_t nonce_mask[4];
	int obs_count;
	int64_t obs_samples[8];
	uint8_t obs_channels[8];
	int n_obs;
};

struct elrs_proto {
	double fs;
	elrs_event_fn emit;
	void *ctx;
	pthread_mutex_t lock;
	struct elrs_link links[MAX_LINKS];
	struct disc_cand cands[MAX_CANDS];
	int cand_next;
	uint32_t next_gen;
	int64_t latest_sample;
	uint64_t n_packets, n_locked, n_tlm, n_crsf, n_mavlink;
};

struct elrs_proto *elrs_proto_new(double fs, elrs_event_fn emit, void *ctx)
{
	struct elrs_proto *p = calloc(1, sizeof(*p));

	if (!p)
		return NULL;
	p->fs = fs;
	p->emit = emit;
	p->ctx = ctx;
	pthread_mutex_init(&p->lock, NULL);
	return p;
}

void elrs_proto_free(struct elrs_proto *p)
{
	if (!p)
		return;
	pthread_mutex_destroy(&p->lock);
	free(p);
}

/* ---- overflow-safe bounded string builder ----------------------------------------------------- */

void elrs_sb_init(struct elrs_sb *sb, char *buf, size_t cap)
{
	sb->buf = buf;
	sb->cap = cap;
	sb->len = 0;
	sb->truncated = 0;
	if (cap > 0)
		buf[0] = '\0';
}

void elrs_sb_puts(struct elrs_sb *sb, const char *s)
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

void elrs_sb_printf(struct elrs_sb *sb, const char *fmt, ...)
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

void elrs_sb_put_json_str(struct elrs_sb *sb, const char *s)
{
	elrs_sb_puts(sb, "\"");
	for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
		if (*p == '"' || *p == '\\')
			elrs_sb_printf(sb, "\\%c", (char)*p);
		else if (*p == '\n')
			elrs_sb_puts(sb, "\\n");
		else if (*p == '\r')
			elrs_sb_puts(sb, "\\r");
		else if (*p == '\t')
			elrs_sb_puts(sb, "\\t");
		else if (*p < 0x20 || *p == 0x7f)
			elrs_sb_printf(sb, "\\u%04x", (unsigned)*p);
		else if (sb->len + 1 < sb->cap) {
			sb->buf[sb->len++] = (char)*p;
			sb->buf[sb->len] = '\0';
		} else {
			sb->truncated = 1;
		}
	}
	elrs_sb_puts(sb, "\"");
}

static void emit_json(struct elrs_proto *p, const char *buf, size_t len)
{
	if (p->emit && len > 0)
		p->emit(p->ctx, buf, len);
}

static void hex_encode(const uint8_t *src, int len, char *dst)
{
	static const char hex[] = "0123456789abcdef";

	for (int i = 0; i < len; i++) {
		dst[2 * i] = hex[src[i] >> 4];
		dst[2 * i + 1] = hex[src[i] & 0x0Fu];
	}
	dst[2 * len] = '\0';
}

static const char *state_name(enum link_state st)
{
	switch (st) {
	case LINK_DISCOVERING: return "discovering";
	case LINK_SEED_SEARCH: return "searching";
	case LINK_LOCKED:      return "locked";
	default:               return "free";
	}
}

static void append_gps_json(struct elrs_sb *sb, const struct elrs_rx_meta *m)
{
	if (!m || !m->has_fix)
		return;
	elrs_sb_printf(sb, ",\"rx_gps\":{\"lat\":%.7f,\"lon\":%.7f,\"alt_m\":%.1f,\"dims\":%d}",
		       m->fix.lat, m->fix.lon, m->fix.alt_m, m->fix.dims);
}

static void emit_lock_event(struct elrs_proto *p, const struct elrs_link *l, const struct elrs_rx_meta *m)
{
	char buf[768];
	struct elrs_sb sb;

	elrs_sb_init(&sb, buf, sizeof(buf));
	elrs_sb_printf(&sb,
		       "{\"event\":\"lock\",\"t_ns\":%llu,\"uid\":\"%02x%02x\",\"seed\":\"%08x\","
		       "\"version\":%d,\"rate\":\"%s\",\"modem\":\"%s\",\"phase\":%d,\"channel\":%d,"
		       "\"gemini\":%s,\"tlm_denom\":%d,\"state\":\"%s\"",
		       (unsigned long long)(m ? m->t_ns : 0), l->uid4, l->uid5, l->seed,
		       l->version, elrs_rates[l->rate_id].name,
		       l->modem == ELRS_MODEM_FLRC ? "flrc" : (l->modem == ELRS_MODEM_GFSK ? "gfsk" : "lora"),
		       l->fhss_phase, m ? m->channel : l->last_channel,
		       l->gemini_mode ? "true" : "false", l->tlm_denom, state_name(l->state));
	append_gps_json(&sb, m);
	elrs_sb_puts(&sb, "}");
	emit_json(p, sb.buf, sb.len);
}

/* ---- CRSF and MAVLink frame decoders ---------------------------------------------------------- */

static void emit_crsf_frame(struct elrs_proto *p, struct elrs_link *l, const struct elrs_rx_meta *m,
			    const uint8_t *frame, int total_len)
{
	uint8_t type = frame[2];
	const uint8_t *pl = frame + 3;
	int pl_len = total_len - 4;
	char hex[REASM_MAX * 2 + 1];
	char decoded[512];
	char buf[1536];
	struct elrs_sb dsb, sb;

	hex_encode(frame, total_len, hex);
	l->crsf_count++;
	p->n_crsf++;
	elrs_sb_init(&dsb, decoded, sizeof(decoded));

	if (type == 0x02 && pl_len >= 15) {		/* CRSF_FRAMETYPE_GPS */
		int32_t lat = (int32_t)((uint32_t)pl[0] << 24 | (uint32_t)pl[1] << 16 |
					(uint32_t)pl[2] << 8 | pl[3]);
		int32_t lon = (int32_t)((uint32_t)pl[4] << 24 | (uint32_t)pl[5] << 16 |
					(uint32_t)pl[6] << 8 | pl[7]);
		uint16_t gspd = (uint16_t)((uint16_t)pl[8] << 8 | pl[9]);
		uint16_t hdg = (uint16_t)((uint16_t)pl[10] << 8 | pl[11]);
		uint16_t alt = (uint16_t)((uint16_t)pl[12] << 8 | pl[13]);
		uint8_t sats = pl[14];

		elrs_sb_printf(&dsb,
			       ",\"crsf_name\":\"GPS\",\"gps\":{\"lat\":%.7f,\"lon\":%.7f,"
			       "\"speed_kmh\":%.1f,\"heading_deg\":%.2f,\"alt_m\":%d,\"sats\":%u}",
			       (double)lat * 1e-7, (double)lon * 1e-7, (double)gspd * 0.1,
			       (double)hdg * 0.01, (int)alt - 1000, (unsigned)sats);
	} else if (type == 0x07 && pl_len >= 2) {	/* CRSF_FRAMETYPE_VARIO */
		int16_t vspd = (int16_t)((uint16_t)pl[0] << 8 | pl[1]);

		elrs_sb_printf(&dsb, ",\"crsf_name\":\"VARIO\",\"vario\":{\"vertical_mps\":%.2f}",
			       (double)vspd * 0.01);
	} else if (type == 0x08 && pl_len >= 8) {	/* CRSF_FRAMETYPE_BATTERY_SENSOR */
		uint16_t mv = (uint16_t)((uint16_t)pl[0] << 8 | pl[1]);
		uint16_t ma = (uint16_t)((uint16_t)pl[2] << 8 | pl[3]);
		uint32_t mah = ((uint32_t)pl[4] << 16) | ((uint32_t)pl[5] << 8) | pl[6];
		uint8_t pct = pl[7];

		elrs_sb_printf(&dsb,
			       ",\"crsf_name\":\"BATTERY\",\"battery\":{\"voltage_v\":%.1f,"
			       "\"current_a\":%.1f,\"mah\":%u,\"remaining_pct\":%u}",
			       (double)mv * 0.1, (double)ma * 0.1, (unsigned)mah, (unsigned)pct);
	} else if (type == 0x09 && pl_len >= 2) {	/* CRSF_FRAMETYPE_BARO_ALTITUDE */
		uint16_t raw_alt = (uint16_t)((uint16_t)pl[0] << 8 | pl[1]);
		double alt_m = (raw_alt & 0x8000u) ? (double)(raw_alt & 0x7FFFu)
						   : ((double)raw_alt - 10000.0) * 0.1;

		if (pl_len >= 4) {
			int16_t vspd = (int16_t)((uint16_t)pl[2] << 8 | pl[3]);

			elrs_sb_printf(&dsb,
				       ",\"crsf_name\":\"BARO_ALTITUDE\",\"baro\":{\"alt_m\":%.1f,\"vertical_mps\":%.2f}",
				       alt_m, (double)vspd * 0.01);
		} else {
			elrs_sb_printf(&dsb, ",\"crsf_name\":\"BARO_ALTITUDE\",\"baro\":{\"alt_m\":%.1f}",
				       alt_m);
		}
	} else if (type == 0x0A && pl_len >= 2) {	/* CRSF_FRAMETYPE_AIRSPEED */
		uint16_t aspd = (uint16_t)((uint16_t)pl[0] << 8 | pl[1]);

		elrs_sb_printf(&dsb, ",\"crsf_name\":\"AIRSPEED\",\"airspeed\":{\"kmh\":%.1f}",
			       (double)aspd * 0.1);
	} else if (type == 0x0D && pl_len >= 3) {	/* CRSF_FRAMETYPE_TEMP */
		int16_t t0 = (int16_t)((uint16_t)pl[1] << 8 | pl[2]);

		elrs_sb_printf(&dsb, ",\"crsf_name\":\"TEMP\",\"temp\":{\"source_id\":%u,\"temp_c\":%.1f}",
			       (unsigned)pl[0], (double)t0 * 0.1);
	} else if (type == 0x0E && pl_len >= 3) {	/* CRSF_FRAMETYPE_CELLS */
		int ncells = (pl_len - 1) / 2;

		if (ncells > 16)
			ncells = 16;
		elrs_sb_printf(&dsb, ",\"crsf_name\":\"CELLS\",\"cells\":{\"source_id\":%u,\"v\":[",
			       (unsigned)pl[0]);
		for (int c = 0; c < ncells; c++) {
			uint16_t mv = (uint16_t)((uint16_t)pl[1 + 2 * c] << 8 | pl[2 + 2 * c]);

			elrs_sb_printf(&dsb, "%s%.3f", c ? "," : "", (double)mv * 0.001);
		}
		elrs_sb_puts(&dsb, "]}");
	} else if (type == 0x1E && pl_len >= 6) {	/* CRSF_FRAMETYPE_ATTITUDE */
		int16_t pitch = (int16_t)((uint16_t)pl[0] << 8 | pl[1]);
		int16_t roll = (int16_t)((uint16_t)pl[2] << 8 | pl[3]);
		int16_t yaw = (int16_t)((uint16_t)pl[4] << 8 | pl[5]);
		double pr = (double)pitch * 1e-4, rr = (double)roll * 1e-4, yr = (double)yaw * 1e-4;

		elrs_sb_printf(&dsb,
			       ",\"crsf_name\":\"ATTITUDE\",\"attitude\":{\"pitch_rad\":%.4f,"
			       "\"roll_rad\":%.4f,\"yaw_rad\":%.4f,\"pitch_deg\":%.1f,\"roll_deg\":%.1f,\"yaw_deg\":%.1f}",
			       pr, rr, yr, pr * 57.2957795, rr * 57.2957795, yr * 57.2957795);
	} else if (type == 0x21 && pl_len >= 1) {	/* CRSF_FRAMETYPE_FLIGHT_MODE */
		char mode[64];
		int j = 0;

		for (int i = 0; i < pl_len && j < (int)sizeof(mode) - 1 && pl[i]; i++)
			mode[j++] = (char)pl[i];
		mode[j] = '\0';
		elrs_sb_puts(&dsb, ",\"crsf_name\":\"FLIGHT_MODE\",\"flight_mode\":");
		elrs_sb_put_json_str(&dsb, mode);
	} else if (type == 0x14 && pl_len >= 10) {	/* CRSF_FRAMETYPE_LINK_STATISTICS */
		elrs_sb_printf(&dsb,
			       ",\"crsf_name\":\"LINK_STATS\",\"link_stats\":{\"ul_rssi1\":-%u,\"ul_rssi2\":-%u,"
			       "\"ul_lq\":%u,\"ul_snr\":%d,\"ant\":%u,\"rf_mode\":%u,\"tx_pwr\":%u,"
			       "\"dl_rssi\":-%u,\"dl_lq\":%u,\"dl_snr\":%d}",
			       (unsigned)pl[0], (unsigned)pl[1], (unsigned)pl[2], (int)(int8_t)pl[3],
			       (unsigned)pl[4], (unsigned)pl[5], (unsigned)pl[6],
			       (unsigned)pl[7], (unsigned)pl[8], (int)(int8_t)pl[9]);
	}

	elrs_sb_init(&sb, buf, sizeof(buf));
	elrs_sb_printf(&sb,
		       "{\"event\":\"crsf\",\"t_ns\":%llu,\"uid\":\"%02x%02x\",\"seed\":\"%08x\","
		       "\"version\":%d,\"rate\":\"%s\",\"channel\":%d,\"crsf_type\":\"0x%02x\","
		       "\"raw\":\"%s\"%s",
		       (unsigned long long)m->t_ns, l->uid4, l->uid5, l->has_seed ? l->seed : 0u,
		       l->version, elrs_rates[l->rate_id].name, m->channel, (unsigned)type, hex, dsb.buf);
	append_gps_json(&sb, m);
	elrs_sb_puts(&sb, "}");
	emit_json(p, sb.buf, sb.len);
}

static uint16_t rd_u16_le(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int16_t rd_i16_le(const uint8_t *p)
{
	return (int16_t)rd_u16_le(p);
}

static uint32_t rd_u32_le(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int32_t rd_i32_le(const uint8_t *p)
{
	return (int32_t)rd_u32_le(p);
}

static float rd_f32_le(const uint8_t *p)
{
	uint32_t u = rd_u32_le(p);
	float f = 0.0f;

	memcpy(&f, &u, sizeof(f));
	return f;
}

/* MAVLink X.25 CRC-16 (ITU-T V.41 / MCRF4XX) + CRC_EXTRA lookup for common/ArduPilot messages. */
static uint16_t mavlink_crc_accum(uint8_t b, uint16_t crc)
{
	uint8_t tmp = (uint8_t)(b ^ (uint8_t)(crc & 0xFFu));

	tmp = (uint8_t)(tmp ^ (uint8_t)(tmp << 4));
	return (uint16_t)((crc >> 8) ^ ((uint16_t)tmp << 8) ^ ((uint16_t)tmp << 3) ^ ((uint16_t)tmp >> 4));
}

struct mav_msg_meta {
	uint32_t msgid;
	uint8_t crc_extra;
	const char *name;
};

static const struct mav_msg_meta mav_known_msgs[] = {
	{ 0,     50,  "HEARTBEAT" },
	{ 1,     124, "SYS_STATUS" },
	{ 2,     137, "SYSTEM_TIME" },
	{ 24,    24,  "GPS_RAW_INT" },
	{ 27,    144, "RAW_IMU" },
	{ 29,    115, "SCALED_PRESSURE" },
	{ 30,    39,  "ATTITUDE" },
	{ 32,    185, "LOCAL_POSITION_NED" },
	{ 33,    104, "GLOBAL_POSITION_INT" },
	{ 35,    244, "RC_CHANNELS_RAW" },
	{ 36,    222, "SERVO_OUTPUT_RAW" },
	{ 42,    28,  "MISSION_CURRENT" },
	{ 62,    183, "NAV_CONTROLLER_OUTPUT" },
	{ 65,    118, "RC_CHANNELS" },
	{ 74,    20,  "VFR_HUD" },
	{ 111,   34,  "TIMESYNC" },
	{ 116,   76,  "SCALED_IMU2" },
	{ 125,   203, "POWER_STATUS" },
	{ 129,   46,  "SCALED_IMU3" },
	{ 136,   1,   "TERRAIN_REPORT" },
	{ 141,   47,  "ALTITUDE" },
	{ 147,   154, "BATTERY_STATUS" },
	{ 152,   208, "MEMINFO" },
	{ 163,   127, "AHRS" },
	{ 165,   21,  "HWSTATUS" },
	{ 168,   1,   "WIND" },
	{ 178,   47,  "AHRS2" },
	{ 193,   71,  "EKF_STATUS_REPORT" },
	{ 241,   90,  "VIBRATION" },
	{ 242,   104, "HOME_POSITION" },
	{ 253,   83,  "STATUSTEXT" },
	{ 11020, 205, "AOA_SSA" },
};

static const struct mav_msg_meta *mav_lookup(uint32_t msgid)
{
	for (size_t i = 0; i < sizeof(mav_known_msgs) / sizeof(mav_known_msgs[0]); i++) {
		if (mav_known_msgs[i].msgid == msgid)
			return &mav_known_msgs[i];
	}
	return NULL;
}

static int mavlink_check_crc(const uint8_t *frame, int v2, uint8_t pl_len, uint32_t msgid)
{
	const struct mav_msg_meta *mm = mav_lookup(msgid);

	if (!mm)
		return 1;	/* unknown dialect msgid: accept on structural framing */
	int hdr = v2 ? 10 : 6;
	uint16_t crc = 0xFFFFu;

	for (int i = 1; i < hdr + (int)pl_len; i++)
		crc = mavlink_crc_accum(frame[i], crc);
	crc = mavlink_crc_accum(mm->crc_extra, crc);
	uint16_t rx_crc = rd_u16_le(frame + hdr + pl_len);

	return crc == rx_crc;
}

static const char *ardupilot_mode_name(uint8_t mav_type, uint32_t mode)
{
	if (mav_type == 2u || mav_type == 3u || mav_type == 4u || mav_type == 13u || mav_type == 14u) {
		static const char *const copter[] = {
			"STABILIZE", "ACRO", "ALT_HOLD", "AUTO", "GUIDED", "LOITER", "RTL", "CIRCLE",
			NULL, "LAND", NULL, "DRIFT", NULL, "SPORT", "FLIP", "AUTOTUNE", "POSHOLD",
			"BRAKE", "THROW", "AVOID_ADSB", "GUIDED_NOGPS", "SMART_RTL", "FLOWHOLD", "FOLLOW"
		};
		if (mode < sizeof(copter) / sizeof(copter[0]) && copter[mode])
			return copter[mode];
	} else if (mav_type == 1u) {
		static const char *const plane[] = {
			"MANUAL", "CIRCLE", "STABILIZE", "TRAINING", "ACRO", "FBWA", "FBWB", "CRUISE",
			"AUTOTUNE", NULL, "AUTO", "RTL", "LOITER", "TAKEOFF", "AVOID_ADSB", "GUIDED",
			NULL, "QSTABILIZE", "QHOVER", "QLOITER", "QLAND", "QRTL"
		};
		if (mode < sizeof(plane) / sizeof(plane[0]) && plane[mode])
			return plane[mode];
	}
	return NULL;
}

static void emit_mavlink_frame(struct elrs_proto *p, struct elrs_link *l, const struct elrs_rx_meta *m,
			       const uint8_t *frame, int total_len)
{
	int v2 = frame[0] == 0xFDu;
	int hdr = v2 ? 10 : 6;
	uint8_t pl_len = frame[1];
	uint8_t seq = v2 ? frame[4] : frame[2];
	uint8_t sysid = v2 ? frame[5] : frame[3];
	uint8_t compid = v2 ? frame[6] : frame[4];
	uint32_t msgid = v2 ? ((uint32_t)frame[7] | ((uint32_t)frame[8] << 8) | ((uint32_t)frame[9] << 16))
			    : (uint32_t)frame[5];
	const struct mav_msg_meta *mm = mav_lookup(msgid);
	uint8_t pl[256] = { 0 };
	char hex[REASM_MAX * 2 + 1];
	char decoded[768];
	char buf[2048];
	struct elrs_sb dsb, sb;

	if (pl_len > 0 && hdr + pl_len <= total_len)
		memcpy(pl, frame + hdr, pl_len);

	hex_encode(frame, total_len, hex);
	l->mavlink_count++;
	p->n_mavlink++;
	elrs_sb_init(&dsb, decoded, sizeof(decoded));
	if (mm)
		elrs_sb_printf(&dsb, ",\"mav_name\":\"%s\"", mm->name);

	if (msgid == 0u && pl_len >= 6) {		/* HEARTBEAT */
		uint32_t custom_mode = rd_u32_le(pl);
		uint8_t mtype = pl[4], autopilot = pl[5], base_mode = pl[6], sys_status = pl[7];
		int armed = (base_mode & 0x80u) != 0;
		const char *fm = (autopilot == 3u) ? ardupilot_mode_name(mtype, custom_mode) : NULL;

		elrs_sb_printf(&dsb,
			       ",\"heartbeat\":{\"type\":%u,\"autopilot\":%u,"
			       "\"base_mode\":%u,\"custom_mode\":%u,\"sys_status\":%u,\"armed\":%s}",
			       (unsigned)mtype, (unsigned)autopilot, (unsigned)base_mode,
			       (unsigned)custom_mode, (unsigned)sys_status, armed ? "true" : "false");
		if (fm) {
			elrs_sb_puts(&dsb, ",\"flight_mode\":");
			elrs_sb_put_json_str(&dsb, fm);
		}
	} else if (msgid == 1u && pl_len >= 16) {	/* SYS_STATUS */
		uint16_t load = rd_u16_le(pl + 12);
		uint16_t mv = rd_u16_le(pl + 14);
		int16_t ca = rd_i16_le(pl + 16);
		int8_t rem = (int8_t)pl[30];

		if (mv > 0 && mv != 0xFFFFu) {
			elrs_sb_printf(&dsb,
				       ",\"battery\":{\"voltage_v\":%.2f,\"current_a\":%.2f,"
				       "\"mah\":0,\"remaining_pct\":%d,\"load_pct\":%.1f}",
				       (double)mv * 1e-3, ca >= 0 ? (double)ca * 1e-2 : 0.0,
				       rem >= 0 ? (int)rem : 0, (double)load * 0.1);
		}
	} else if (msgid == 24u && pl_len >= 20) {	/* GPS_RAW_INT */
		int32_t lat = rd_i32_le(pl + 8);
		int32_t lon = rd_i32_le(pl + 12);
		int32_t alt_mm = rd_i32_le(pl + 16);
		uint16_t vel = rd_u16_le(pl + 24);
		uint16_t cog = rd_u16_le(pl + 26);
		uint8_t fix_type = pl[28], sats = pl[29];

		elrs_sb_printf(&dsb,
			       ",\"gps\":{\"lat\":%.7f,\"lon\":%.7f,"
			       "\"speed_kmh\":%.1f,\"heading_deg\":%.2f,\"alt_m\":%d,\"sats\":%u,\"fix_type\":%u}",
			       (double)lat * 1e-7, (double)lon * 1e-7,
			       vel != 0xFFFFu ? (double)vel * 0.036 : 0.0,
			       cog != 0xFFFFu ? (double)cog * 0.01 : 0.0,
			       alt_mm / 1000, (unsigned)sats, (unsigned)fix_type);
	} else if (msgid == 29u && pl_len >= 8) {	/* SCALED_PRESSURE */
		float press_abs = rd_f32_le(pl + 4);
		int16_t temp_c100 = rd_i16_le(pl + 12);

		if (isfinite(press_abs)) {
			elrs_sb_printf(&dsb, ",\"pressure\":{\"press_hpa\":%.2f,\"temp_c\":%.1f}",
				       (double)press_abs, (double)temp_c100 * 0.01);
		}
	} else if (msgid == 30u && pl_len >= 12) {	/* ATTITUDE */
		float roll = rd_f32_le(pl + 4);
		float pitch = rd_f32_le(pl + 8);
		float yaw = rd_f32_le(pl + 12);

		if (isfinite(roll) && isfinite(pitch) && isfinite(yaw)) {
			elrs_sb_printf(&dsb,
				       ",\"attitude\":{\"pitch_rad\":%.4f,\"roll_rad\":%.4f,\"yaw_rad\":%.4f,"
				       "\"pitch_deg\":%.1f,\"roll_deg\":%.1f,\"yaw_deg\":%.1f}",
				       (double)pitch, (double)roll, (double)yaw,
				       (double)pitch * 57.2957795, (double)roll * 57.2957795,
				       (double)yaw * 57.2957795);
		}
	} else if (msgid == 33u && pl_len >= 16) {	/* GLOBAL_POSITION_INT */
		int32_t lat = rd_i32_le(pl + 4);
		int32_t lon = rd_i32_le(pl + 8);
		int32_t alt_mm = rd_i32_le(pl + 12);
		int32_t rel_mm = rd_i32_le(pl + 16);
		int16_t vx = rd_i16_le(pl + 20);
		int16_t vy = rd_i16_le(pl + 22);
		int16_t vz = rd_i16_le(pl + 24);
		uint16_t hdg = rd_u16_le(pl + 26);

		elrs_sb_printf(&dsb,
			       ",\"global_pos\":{\"lat\":%.7f,\"lon\":%.7f,\"alt_m\":%.1f,"
			       "\"rel_alt_m\":%.1f,\"heading_deg\":%.2f,\"vx\":%.2f,\"vy\":%.2f,\"vz\":%.2f}",
			       (double)lat * 1e-7, (double)lon * 1e-7,
			       (double)alt_mm * 1e-3, (double)rel_mm * 1e-3,
			       hdg != 0xFFFFu ? (double)hdg * 0.01 : 0.0,
			       (double)vx * 0.01, (double)vy * 0.01, (double)vz * 0.01);
	} else if ((msgid == 65u || msgid == 35u) && pl_len >= 12) {	/* RC_CHANNELS / RC_CHANNELS_RAW */
		uint8_t chancnt = (msgid == 65u) ? pl[40] : 8u;
		uint8_t rssi = (msgid == 65u) ? pl[41] : pl[21];

		elrs_sb_printf(&dsb,
			       ",\"rc_channels\":{\"count\":%u,\"rssi\":%u,\"ch\":[%u,%u,%u,%u,%u,%u,%u,%u]}",
			       (unsigned)chancnt, (unsigned)rssi,
			       (unsigned)rd_u16_le(pl + 4), (unsigned)rd_u16_le(pl + 6),
			       (unsigned)rd_u16_le(pl + 8), (unsigned)rd_u16_le(pl + 10),
			       (unsigned)rd_u16_le(pl + 12), (unsigned)rd_u16_le(pl + 14),
			       (unsigned)rd_u16_le(pl + 16), (unsigned)rd_u16_le(pl + 18));
	} else if (msgid == 74u && pl_len >= 12) {	/* VFR_HUD */
		float airspd = rd_f32_le(pl);
		float gndspd = rd_f32_le(pl + 4);
		float alt = rd_f32_le(pl + 8);
		float climb = rd_f32_le(pl + 12);
		int16_t heading = rd_i16_le(pl + 16);
		uint16_t throttle = rd_u16_le(pl + 18);

		if (isfinite(airspd) && isfinite(gndspd) && isfinite(alt) && isfinite(climb)) {
			elrs_sb_printf(&dsb,
				       ",\"vfr_hud\":{\"airspeed\":%.1f,\"groundspeed\":%.1f,"
				       "\"alt_m\":%.1f,\"climb\":%.1f,\"heading\":%d,\"throttle\":%u}",
				       (double)airspd, (double)gndspd, (double)alt, (double)climb,
				       (int)heading, (unsigned)throttle);
		}
	} else if (msgid == 125u && pl_len >= 4) {	/* POWER_STATUS */
		uint16_t vcc = rd_u16_le(pl);
		uint16_t vservo = rd_u16_le(pl + 2);
		uint16_t flags = rd_u16_le(pl + 4);

		elrs_sb_printf(&dsb, ",\"power\":{\"vcc_v\":%.2f,\"vservo_v\":%.2f,\"flags\":%u}",
			       (double)vcc * 1e-3, (double)vservo * 1e-3, (unsigned)flags);
	} else if (msgid == 147u && pl_len >= 12) {	/* BATTERY_STATUS */
		int32_t consumed = rd_i32_le(pl);
		int16_t temp_c100 = rd_i16_le(pl + 8);
		uint32_t total_mv = 0;

		for (int c = 0; c < 10; c++) {
			uint16_t v = rd_u16_le(pl + 10 + 2 * c);

			if (v != 0xFFFFu && v > 0)
				total_mv += v;
		}
		int16_t ca = rd_i16_le(pl + 30);
		int8_t rem = (int8_t)pl[35];

		if (total_mv > 0) {
			elrs_sb_printf(&dsb,
				       ",\"battery\":{\"voltage_v\":%.2f,\"current_a\":%.2f,"
				       "\"mah\":%d,\"remaining_pct\":%d",
				       (double)total_mv * 1e-3, ca >= 0 ? (double)ca * 1e-2 : 0.0,
				       consumed >= 0 ? (int)consumed : 0, rem >= 0 ? (int)rem : 0);
			if (temp_c100 != 0x7FFF)
				elrs_sb_printf(&dsb, ",\"temp_c\":%.1f", (double)temp_c100 * 0.01);
			elrs_sb_puts(&dsb, "}");
		}
	} else if (msgid == 193u && pl_len >= 12) {	/* EKF_STATUS_REPORT */
		float vel_v = rd_f32_le(pl);
		float pos_h = rd_f32_le(pl + 4);
		float pos_v = rd_f32_le(pl + 8);
		float comp_v = rd_f32_le(pl + 12);
		uint16_t flags = rd_u16_le(pl + 20);

		if (isfinite(vel_v) && isfinite(pos_h) && isfinite(pos_v) && isfinite(comp_v)) {
			elrs_sb_printf(&dsb,
				       ",\"ekf\":{\"flags\":%u,\"vel_var\":%.3f,\"pos_h_var\":%.3f,"
				       "\"pos_v_var\":%.3f,\"compass_var\":%.3f}",
				       (unsigned)flags, (double)vel_v, (double)pos_h,
				       (double)pos_v, (double)comp_v);
		}
	} else if (msgid == 241u && pl_len >= 20) {	/* VIBRATION */
		float vx = rd_f32_le(pl + 8);
		float vy = rd_f32_le(pl + 12);
		float vz = rd_f32_le(pl + 16);

		if (isfinite(vx) && isfinite(vy) && isfinite(vz)) {
			elrs_sb_printf(&dsb, ",\"vibration\":{\"x\":%.2f,\"y\":%.2f,\"z\":%.2f}",
				       (double)vx, (double)vy, (double)vz);
		}
	} else if (msgid == 242u && pl_len >= 12) {	/* HOME_POSITION */
		int32_t lat = rd_i32_le(pl);
		int32_t lon = rd_i32_le(pl + 4);
		int32_t alt_mm = rd_i32_le(pl + 8);

		elrs_sb_printf(&dsb, ",\"home\":{\"lat\":%.7f,\"lon\":%.7f,\"alt_m\":%.1f}",
			       (double)lat * 1e-7, (double)lon * 1e-7, (double)alt_mm * 1e-3);
	} else if (msgid == 253u && pl_len >= 2) {	/* STATUSTEXT */
		char txt[64];
		int n = pl_len - 1;

		if (n > 50)
			n = 50;
		memcpy(txt, pl + 1, (size_t)n);
		txt[n] = '\0';
		elrs_sb_printf(&dsb, ",\"statustext\":{\"severity\":%u,\"text\":", (unsigned)pl[0]);
		elrs_sb_put_json_str(&dsb, txt);
		elrs_sb_puts(&dsb, "}");
	}

	elrs_sb_init(&sb, buf, sizeof(buf));
	elrs_sb_printf(&sb,
		       "{\"event\":\"mavlink\",\"t_ns\":%llu,\"uid\":\"%02x%02x\",\"seed\":\"%08x\","
		       "\"version\":%d,\"rate\":\"%s\",\"channel\":%d,\"mavlink_ver\":%d,"
		       "\"seq\":%u,\"sysid\":%u,\"compid\":%u,\"msgid\":%u,\"len\":%u,\"raw\":\"%s\"%s",
		       (unsigned long long)m->t_ns, l->uid4, l->uid5, l->has_seed ? l->seed : 0u,
		       l->version, elrs_rates[l->rate_id].name, m->channel, v2 ? 2 : 1,
		       (unsigned)seq, (unsigned)sysid, (unsigned)compid, (unsigned)msgid, (unsigned)pl_len,
		       hex, dsb.buf);
	append_gps_json(&sb, m);
	elrs_sb_puts(&sb, "}");
	emit_json(p, sb.buf, sb.len);
}

static void stubborn_try_parse(struct elrs_proto *p, struct elrs_link *l, const struct elrs_rx_meta *m)
{
	struct stubborn_rx *r = &l->rx;

	while (r->len >= 4) {
		if (l->ota_protocol == 1) {
			/* MAVLink v1 (0xFE) or v2 (0xFD) framing (only when link signals MAVLink OTA). */
			if (r->buf[0] != 0xFEu && r->buf[0] != 0xFDu) {
				memmove(r->buf, r->buf + 1, (size_t)(--r->len));
				continue;
			}
			int v2 = r->buf[0] == 0xFDu;
			int hdr = v2 ? 10 : 6;
			if (v2 && (r->buf[2] & ~0x01u)) {
				/* Unknown MAVLink v2 incompat_flags -> false 0xFD sync byte. */
				memmove(r->buf, r->buf + 1, (size_t)(--r->len));
				continue;
			}
			int sig_len = (v2 && (r->buf[2] & 0x01u)) ? 13 : 0;
			int total = hdr + (int)r->buf[1] + 2 + sig_len;

			if (total > REASM_MAX) {
				memmove(r->buf, r->buf + 1, (size_t)(--r->len));
				continue;
			}
			if (r->len < total)
				break;
			/* Validate MAVLink framing + X.25 CRC-16 (rejects false-sync garbage mid-payload). */
			uint8_t sysid = v2 ? r->buf[5] : r->buf[3];
			uint8_t compid = v2 ? r->buf[6] : r->buf[4];
			uint32_t msgid = v2 ? ((uint32_t)r->buf[7] | ((uint32_t)r->buf[8] << 8) |
					       ((uint32_t)r->buf[9] << 16))
					    : (uint32_t)r->buf[5];
			int known = mav_lookup(msgid) != NULL;

			if (sysid == 0u || compid == 0u || compid > 250u ||
			    (!v2 && !known) || (v2 && msgid > 20000u) ||
			    !mavlink_check_crc(r->buf, v2, r->buf[1], msgid)) {
				memmove(r->buf, r->buf + 1, (size_t)(--r->len));
				continue;
			}
			emit_mavlink_frame(p, l, m, r->buf, total);
			r->len -= total;
			if (r->len > 0)
				memmove(r->buf, r->buf + total, (size_t)r->len);
		} else {
			/* CRSF frame: [addr(0xC8/0xEA/0xEC/0xEE)][len(2..62)][type][payload...][crc8].
			 * Validate sync/address byte first so trailing zero padding never false-syncs. */
			uint8_t addr = r->buf[0];

			if (addr != 0xC8u && addr != 0xEAu && addr != 0xECu && addr != 0xEEu) {
				memmove(r->buf, r->buf + 1, (size_t)(--r->len));
				continue;
			}
			uint8_t flen = r->buf[1];

			if (flen < 2 || flen > 62) {
				memmove(r->buf, r->buf + 1, (size_t)(--r->len));
				continue;
			}
			int total = (int)flen + 2;

			if (r->len < total)
				break;
			uint8_t want_crc = elrs_crsf_crc8(r->buf + 2, (size_t)(flen - 1));

			if (want_crc == r->buf[total - 1]) {
				emit_crsf_frame(p, l, m, r->buf, total);
				r->len -= total;
				if (r->len > 0)
					memmove(r->buf, r->buf + total, (size_t)r->len);
			} else {
				/* CRC mismatch: drop sync byte and resync. */
				memmove(r->buf, r->buf + 1, (size_t)(--r->len));
			}
		}
	}
}

static void stubborn_clear_pend(struct stubborn_rx *r)
{
	for (int i = 0; i < STUBBORN_PEND_MAX; i++)
		r->pend[i].used = 0;
}

static void stubborn_consume_one(struct elrs_proto *p, struct elrs_link *l, const struct elrs_rx_meta *m,
				 uint8_t pkg_idx, const uint8_t *data, int data_len, int is_ota8)
{
	struct stubborn_rx *r = &l->rx;
	uint8_t max_pkg = is_ota8 ? 31u : 63u;
	const uint8_t *src = data;
	int take = data_len;

	if (pkg_idx == 1) {
		if (l->version == 3 && data_len >= 2 && data[0] == 0x10u && data[1] >= 1u && data[1] <= 62u) {
			/* ELRS 3.x MAVLink transfer header: [0x10 (CRSF_ADDRESS_USB), count].
			 * Keep any partial MAVLink frame already buffered if previous transfer finished cleanly! */
			l->ota_protocol = 1;
			if (r->active && r->xfer_rem > 0)
				r->len = 0;
			r->xfer_rem = (int)data[1];
			src = data + 2;
			take = data_len - 2;
			if (take > r->xfer_rem)
				take = r->xfer_rem;
			r->xfer_rem -= take;
			r->active = 1;
			r->expect_pkg = 2;
		} else {
			/* CRSF (each StubbornSender transfer is one self-contained CRSF frame, so reset
			 * any leftover trailing zero padding from the prior frame) or ELRS 4.x unframed
			 * MAVLink (preserve partial MAVLink bytes on normal wraparound). */
			if (l->ota_protocol == 0 || !(r->active && r->expect_pkg == 1))
				r->len = 0;
			r->xfer_rem = -1;
			r->active = 1;
			r->expect_pkg = 2;
		}
	} else if (pkg_idx == 0) {
		if (r->active && r->xfer_rem > 0) {
			take = data_len > r->xfer_rem ? r->xfer_rem : data_len;
			r->xfer_rem -= take;
			r->expect_pkg = 1;
		} else if (r->active && r->xfer_rem == 0) {
			r->last_pkg = 0;
			r->last_chunk_len = data_len;
			memcpy(r->last_chunk, data, (size_t)data_len);
			r->has_last = 1;
			r->expect_pkg = 1;
			return;
		} else if (l->version == 3 && data_len >= 3 && data[0] == 0x10u &&
			   data[1] >= 1u && data[1] <= (uint8_t)(data_len - 2)) {
			l->ota_protocol = 1;
			if (r->active && r->xfer_rem > 0)
				r->len = 0;
			src = data + 2;
			take = (int)data[1];
			r->xfer_rem = 0;
			r->active = 1;
			r->expect_pkg = 1;
		} else if (r->active && r->xfer_rem < 0 && r->expect_pkg > 1) {
			r->expect_pkg = 1;
		} else {
			r->len = 0;
			r->active = 0;
			r->xfer_rem = 0;
			r->expect_pkg = 1;
			return;
		}
	} else {
		if (r->xfer_rem >= 0) {
			take = data_len > r->xfer_rem ? r->xfer_rem : data_len;
			r->xfer_rem -= take;
		}
		r->expect_pkg = (uint8_t)((pkg_idx % max_pkg) + 1u);
	}

	r->last_pkg = pkg_idx;
	r->last_chunk_len = data_len;
	memcpy(r->last_chunk, data, (size_t)data_len);
	r->has_last = 1;

	if (take <= 0)
		return;
	if (r->len + take > REASM_MAX) {
		r->len = 0;
		r->active = 0;
		r->xfer_rem = 0;
		stubborn_clear_pend(r);
		return;
	}
	memcpy(r->buf + r->len, src, (size_t)take);
	r->len += take;
	stubborn_try_parse(p, l, m);
}

/* Reassemble ExpressLRS StubbornSender downlink telemetry stream with out-of-order multi-worker
 * chunk reordering (handles workers finishing pkg N+1 or pkg 0 slightly before pkg N). */
static void stubborn_feed(struct elrs_proto *p, struct elrs_link *l, const struct elrs_rx_meta *m,
			  uint8_t pkg_idx, const uint8_t *data, int data_len, int is_ota8)
{
	struct stubborn_rx *r = &l->rx;
	uint8_t max_pkg = is_ota8 ? 31u : 63u;

	if (data_len <= 0 || data_len > (int)sizeof(r->last_chunk))
		return;

	/* ExpressLRS StubbornSender RESYNC packet (packageIndex == maxPackageIndex: 31 OTA8 / 63 OTA4). */
	if (pkg_idx == max_pkg) {
		r->len = 0;
		r->active = 0;
		r->xfer_rem = 0;
		r->expect_pkg = 1;
		r->has_last = 0;
		stubborn_clear_pend(r);
		return;
	}

	/* Deduplicate StubbornSender retransmissions (and simultaneous Gemini partner packets).
	 * Special case for OTA8 folded LINKSTATS: if pkg_idx first arrived folded (6 bytes) and is
	 * retransmitted unfolded (10 bytes, matching prefix) because TX missed the folded packet,
	 * append the extra 4 tail bytes so the byte offset stays locked to StubbornSender! */
	if (r->has_last && pkg_idx == r->last_pkg) {
		int min_len = data_len < r->last_chunk_len ? data_len : r->last_chunk_len;

		if (memcmp(r->last_chunk, data, (size_t)min_len) == 0) {
			if (data_len > r->last_chunk_len && r->active) {
				int extra = data_len - r->last_chunk_len;

				if (r->xfer_rem >= 0) {
					if (extra > r->xfer_rem)
						extra = r->xfer_rem;
					r->xfer_rem -= extra;
				}
				if (extra > 0 && r->len + extra <= REASM_MAX) {
					memcpy(r->buf + r->len, data + r->last_chunk_len, (size_t)extra);
					r->len += extra;
					stubborn_try_parse(p, l, m);
				}
				r->last_chunk_len = data_len;
				memcpy(r->last_chunk, data, (size_t)data_len);
			}
			return;
		}
	}

	/* Handle in-order chunk (or start of a new transfer at pkg_idx == 1). */
	int is_expected = (pkg_idx == 1) ||
			  (r->active && pkg_idx == r->expect_pkg) ||
			  (pkg_idx == 0 && (!r->active || r->xfer_rem <= data_len || r->xfer_rem < 0));

	if (!is_expected) {
		/* Stash slightly-early chunks from parallel workers (e.g. pkg N+1, N+2, or early final pkg 0). */
		int ahead = (r->active && r->expect_pkg >= 1)
				? (pkg_idx == 0 ? 1 : (int)pkg_idx - (int)r->expect_pkg)
				: -1;
		int can_stash = (r->active && ((pkg_idx == 0) || (ahead >= 1 && ahead <= 3)));

		if (can_stash) {
			/* Avoid duplicating an already-stashed identical chunk. */
			int free_slot = -1;

			for (int i = 0; i < STUBBORN_PEND_MAX; i++) {
				if (r->pend[i].used && r->pend[i].pkg_idx == pkg_idx) {
					if (r->pend[i].data_len == data_len &&
					    memcmp(r->pend[i].data, data, (size_t)data_len) == 0)
						return;
					free_slot = i;
					break;
				}
				if (!r->pend[i].used && free_slot < 0)
					free_slot = i;
			}
			if (free_slot >= 0) {
				r->pend[free_slot].used = 1;
				r->pend[free_slot].pkg_idx = pkg_idx;
				r->pend[free_slot].data_len = data_len;
				r->pend[free_slot].is_ota8 = is_ota8;
				memcpy(r->pend[free_slot].data, data, (size_t)data_len);
				return;
			}
		}
		/* Unrecoverable gap: discard partial frame until next pkg_idx == 1. */
		r->len = 0;
		r->active = 0;
		r->xfer_rem = 0;
		stubborn_clear_pend(r);
		return;
	}

	/* If a fresh transfer starts at pkg_idx == 1, check if pkg 2+ was already stashed from this transfer;
	 * otherwise clear stale pending chunks from any abandoned older transfer. */
	if (pkg_idx == 1 && r->active && r->xfer_rem > 0)
		stubborn_clear_pend(r);

	stubborn_consume_one(p, l, m, pkg_idx, data, data_len, is_ota8);

	/* Drain any stashed chunks that are now in-order! */
	for (int step = 0; step < STUBBORN_PEND_MAX && r->active; step++) {
		int found = -1;

		for (int i = 0; i < STUBBORN_PEND_MAX; i++) {
			if (!r->pend[i].used)
				continue;
			if (r->pend[i].pkg_idx == r->expect_pkg ||
			    (r->pend[i].pkg_idx == 0 && r->xfer_rem >= 0 && r->xfer_rem <= r->pend[i].data_len)) {
				found = i;
				break;
			}
		}
		if (found < 0)
			break;
		struct stubborn_pend item = r->pend[found];

		r->pend[found].used = 0;
		if (r->has_last && item.pkg_idx == r->last_pkg &&
		    item.data_len == r->last_chunk_len &&
		    memcmp(r->last_chunk, item.data, (size_t)item.data_len) == 0)
			continue;
		(void)max_pkg;
		stubborn_consume_one(p, l, m, item.pkg_idx, item.data, item.data_len, item.is_ota8);
	}
}

/* ---- link management & hop observation -------------------------------------------------------- */

static int find_rate_by_sync(int modem, int version, int code)
{
	for (int r = 0; r < ELRS_RATE_COUNT; r++) {
		if (elrs_rates[r].modem != modem)
			continue;
		if (version == 3 && elrs_rates[r].enum_v3 == code)
			return r;
		if (version == 4 && elrs_rates[r].enum_v4 == code)
			return r;
	}
	return -1;
}

static void expire_links_locked(struct elrs_proto *p, int64_t now_sample)
{
	if (now_sample <= 0)
		return;
	if (now_sample > p->latest_sample)
		p->latest_sample = now_sample;
	int64_t cutoff = p->latest_sample - (int64_t)llround(LINK_EXPIRE_S * p->fs);

	for (int i = 0; i < MAX_LINKS; i++) {
		struct elrs_link *l = &p->links[i];

		if (l->state != LINK_FREE && l->last_sample >= 0 && l->last_sample < cutoff)
			memset(l, 0, sizeof(*l));
	}
}

static struct elrs_link *alloc_link(struct elrs_proto *p, int64_t now_sample)
{
	struct elrs_link *oldest_normal = NULL, *oldest_any = NULL;

	expire_links_locked(p, now_sample);
	for (int i = 0; i < MAX_LINKS; i++) {
		if (p->links[i].state == LINK_FREE) {
			memset(&p->links[i], 0, sizeof(p->links[i]));
			p->links[i].gen = ++p->next_gen;
			return &p->links[i];
		}
		if (p->links[i].searching)
			continue;
		if (!oldest_any || p->links[i].last_sample < oldest_any->last_sample)
			oldest_any = &p->links[i];
		if (p->links[i].priority <= 0 &&
		    (!oldest_normal || p->links[i].last_sample < oldest_normal->last_sample))
			oldest_normal = &p->links[i];
	}
	struct elrs_link *victim = oldest_normal ? oldest_normal : (oldest_any ? oldest_any : &p->links[0]);

	memset(victim, 0, sizeof(*victim));
	victim->gen = ++p->next_gen;
	return victim;
}

/* Returns 1 if `l` is still valid upon return, 0 if invalidated while p->lock was dropped for seed search. */
static int record_hop_and_lock(struct elrs_proto *p, struct elrs_link *l, int channel, int64_t sample,
			       const struct elrs_rx_meta *m)
{
	const struct elrs_rate_info *ri = &elrs_rates[l->rate_id];
	double hop_samples = (double)ri->interval_us * (double)ri->hop_interval * 1e-6 * p->fs;
	double gemini_us = (double)ri->interval_us * 0.35;
	if (gemini_us > 1500.0)
		gemini_us = 1500.0;
	double gemini_win = gemini_us * 1e-6 * p->fs;	/* simultaneous Gemini partner window (< 0.35 * interval) */

	if (l->state == LINK_LOCKED) {
		/* Gently track TX crystal drift on hop transitions so predicted slots stay aligned indefinitely. */
		int same_ch = (channel == l->last_tx_channel) ||
			      (l->gemini_mode && abs(channel - l->last_tx_channel) == ELRS_SYNC_CH);

		if (!same_ch && l->last_tx_sample > 0) {
			double h = (double)(sample - l->base_sample) / hop_samples;
			double err = (h - round(h)) * hop_samples;

			if (fabs(err) < 0.25 * hop_samples)
				l->base_sample += (int64_t)llround(0.2 * err);
		}
		return 1;
	}

	if (l->n_hops == 0) {
		l->base_sample = sample;
		l->last_hop_sample = sample;
		l->hops[0].hop_delta = 0;
		l->hops[0].channel = (uint8_t)channel;
		l->n_hops = 1;
		return 1;
	}

	/* Detect Gemini dual-channel TX: simultaneous partner channel (ch +/- 40) within gemini_win.
	 * Note: once hop_anchor is established, do NOT suppress a new hop whose channel happens to be
	 * prev_ch +/- 40 (1-in-79 chance on consecutive hops); hdelta deduplication below handles same-hop! */
	int prev_ch = (int)l->hops[l->n_hops - 1].channel;
	double dt_last = fabs((double)(sample - l->last_hop_sample));

	if (abs(channel - prev_ch) == ELRS_SYNC_CH &&
	    (dt_last < gemini_win || (l->gemini_mode && !l->has_hop_anchor && dt_last < 1.5 * hop_samples))) {
		if (!l->gemini_mode) {
			l->gemini_mode = 1;
			/* If the previous entry was a false hop transition caused by the other Gemini
			 * channel arriving before gemini_mode was known, roll it back cleanly. */
			if (l->n_hops >= 2 &&
			    (l->hops[l->n_hops - 1].channel % ELRS_SYNC_CH) ==
			    (l->hops[l->n_hops - 2].channel % ELRS_SYNC_CH)) {
				l->n_hops--;
				if (l->n_hops == 1) {
					l->has_hop_anchor = 0;
					l->base_sample = sample;
				}
			}
		}
		if (sample > l->last_hop_sample)
			l->last_hop_sample = sample;
		return 1;
	}

	/* Handle out-of-order worker arrival before the first hop transition is anchored. */
	if (l->n_hops == 1 && !l->has_hop_anchor && sample < l->base_sample) {
		int same_first = (channel == (int)l->hops[0].channel) ||
				 (abs(channel - (int)l->hops[0].channel) == ELRS_SYNC_CH &&
				  (double)(l->base_sample - sample) < 1.5 * hop_samples);

		if (same_first) {
			if (abs(channel - (int)l->hops[0].channel) == ELRS_SYNC_CH)
				l->gemini_mode = 1;
			l->base_sample = sample;
			return 1;
		}
		int64_t later_sample = l->base_sample;
		int later_ch = (int)l->hops[0].channel;

		l->base_sample = sample;
		l->hops[0].channel = (uint8_t)channel;
		sample = later_sample;
		channel = later_ch;
	}

	/* Before hop_anchor is established, ignore subsequent packets belonging to hop 0.
	 * Once hop_anchor is known, exact hdelta computation + deduplication below handles both
	 * same-hop repeats and consecutive hops whose channels happen to differ by 40 in Gemini mode. */
	if (!l->has_hop_anchor) {
		int same_prev = (channel == prev_ch) ||
				(l->gemini_mode && (channel % ELRS_SYNC_CH) == (prev_ch % ELRS_SYNC_CH));
		if (same_prev && dt_last < 1.5 * hop_samples) {
			if (sample > l->last_hop_sample)
				l->last_hop_sample = sample;
			return 1;
		}
	}

	int hdelta;

	if (!l->has_hop_anchor) {
		/* First channel transition: this packet is packet 0 of the new hop!
		 * Use ceil((dt - 0.15*H) / H) so both mid-hop discovery (dt = 0.25..0.75 H) and
		 * hop-start discovery (dt = 1.0 H ± jitter) yield jump = 1. */
		double dt = (double)(sample - l->base_sample);
		int jump = (int)ceil((dt - 0.15 * hop_samples) / hop_samples);

		if (jump < 1)
			jump = 1;
		hdelta = jump;
		l->has_hop_anchor = 1;
		l->hop_anchor_sample = sample;
		l->hop_anchor_idx = hdelta;
		/* Adjust base_sample back to true hop-0 start for locked-mode slot prediction. */
		l->base_sample = sample - (int64_t)llround((double)hdelta * hop_samples);
	} else {
		/* If an earlier packet of the anchor hop arrives out-of-order from a parallel worker,
		 * slide hop_anchor_sample earlier so the anchor stays pinned to slot 0/1 of that hop! */
		if (l->n_hops >= 2 && sample < l->hop_anchor_sample &&
		    (double)(l->hop_anchor_sample - sample) < 0.9 * hop_samples) {
			int a_ch = (int)l->hops[1].channel;

			if (channel == a_ch || (l->gemini_mode && abs(channel - a_ch) == ELRS_SYNC_CH)) {
				l->hop_anchor_sample = sample;
				l->base_sample = sample - (int64_t)llround((double)l->hop_anchor_idx * hop_samples);
				return 1;
			}
		}
		/* hop_anchor_sample is packet 0 of hop_anchor_idx, so packets in hop h fall in
		 * [h, h + 1) hop intervals from anchor; floor(x + 0.15) stays accurate even if
		 * packet 0 of a later hop is missed and we observe packet 3 of 4. */
		hdelta = l->hop_anchor_idx +
			 (int)floor((double)(sample - l->hop_anchor_sample) / hop_samples + 0.15);
	}
	if (sample > l->last_hop_sample)
		l->last_hop_sample = sample;

	/* Ignore duplicate observation on the same hop (or Gemini partner on same hop).
	 * If a DIFFERENT non-Gemini channel lands on an existing hdelta, hop_anchor_sample was
	 * anchored late (e.g. slot 3 on L500 under worker jitter); reset and re-anchor cleanly! */
	for (int i = 0; i < l->n_hops; i++) {
		if (l->hops[i].hop_delta == hdelta) {
			if (l->hops[i].channel == (uint8_t)channel)
				return 1;
			if (abs((int)l->hops[i].channel - channel) == ELRS_SYNC_CH) {
				l->gemini_mode = 1;
				return 1;
			}
			l->n_hops = 1;
			l->has_hop_anchor = 0;
			l->has_sync_phase = 0;
			l->search_tried_hops = 0;
			l->base_sample = sample;
			l->last_hop_sample = sample;
			l->hops[0].hop_delta = 0;
			l->hops[0].channel = (uint8_t)channel;
			l->state = LINK_DISCOVERING;
			return 1;
		}
	}
	if (l->n_hops < MAX_HOPS) {
		l->hops[l->n_hops].hop_delta = hdelta;
		l->hops[l->n_hops].channel = (uint8_t)channel;
		l->n_hops++;
	}

	/* If we already have the exact seed (from FLRC sync word), just lock phase! */
	if (l->has_seed) {
		elrs_fhss_generate_ver(l->seed, l->version, l->fhss_seq);
		int matches = 0, best_p = 0;
		int gem = l->gemini_mode;

		for (int blk = 0; blk < 3; blk++) {
			int base = blk * ELRS_BLOCK_LEN;

			for (int k = 0; k < ELRS_BLOCK_LEN; k++) {
				uint8_t sc = gem ? (uint8_t)(l->fhss_seq[base + k] % ELRS_SYNC_CH)
						 : l->fhss_seq[base + k];
				uint8_t oc = gem ? (uint8_t)(l->hops[0].channel % ELRS_SYNC_CH)
						 : l->hops[0].channel;

				if (sc != oc)
					continue;
				int p0 = base + k;
				int ok = 1;

				for (int i = 0; i < l->n_hops; i++) {
					int idx = (p0 + l->hops[i].hop_delta) % ELRS_FHSS_LEN;

					if (idx < 0)
						idx += ELRS_FHSS_LEN;
					uint8_t c_seq = gem ? (uint8_t)(l->fhss_seq[idx] % ELRS_SYNC_CH)
							    : l->fhss_seq[idx];
					uint8_t c_obs = gem ? (uint8_t)(l->hops[i].channel % ELRS_SYNC_CH)
							    : l->hops[i].channel;

					if (c_seq != c_obs) {
						ok = 0;
						break;
					}
				}
				if (ok) {
					best_p = p0;
					matches++;
				}
			}
		}
		if (matches == 1) {
			l->fhss_phase = best_p;
			l->state = LINK_LOCKED;
			p->n_locked++;
			emit_lock_event(p, l, m);
		}
		return 1;
	}

	/* Need enough distinct hop observations to avoid random false-positive locks:
	 *   has_uid3 (128 seeds):             3 hops
	 *   has_uid4_top2 (32k seeds):        4 hops (5 in blind Gemini without SYNC phase)
	 *   unknown top2 (128k seeds):        5 hops (6 in Gemini) */
	int need = l->has_uid3
		       ? 3
		       : (l->has_uid4_top2
			      ? ((l->gemini_mode && !l->has_sync_phase) ? 5 : 4)
			      : (l->gemini_mode ? 6 : 5));

	if (!l->searching && l->n_hops >= need && l->n_hops > l->search_tried_hops) {
		int link_idx = (int)(l - p->links);
		uint32_t gen = l->gen;
		uint8_t uid4 = l->uid4;
		uint8_t search_uid5 = l->has_uid5_tx ? l->uid5_tx : l->uid5;
		int version = l->version;
		int has_uid4_top2 = l->has_uid4_top2;
		int has_uid3 = l->has_uid3;
		uint8_t uid3 = l->uid3;
		int gemini = l->gemini_mode;
		int fixed_phase = l->has_sync_phase ? l->sync_phase_at_hop0 : -1;
		struct elrs_hop_obs hops[MAX_HOPS];
		int n_hops = l->n_hops;
		uint32_t seed = 0;
		int phase = 0;

		memcpy(hops, l->hops, (size_t)n_hops * sizeof(hops[0]));
		l->state = LINK_SEED_SEARCH;
		l->search_tried_hops = n_hops;
		l->searching = 1;

		/* Release p->lock during 32k/128k seed search so other workers continue uninterrupted. */
		pthread_mutex_unlock(&p->lock);
		int found = seed_search_internal(uid4, search_uid5, version, has_uid4_top2,
						 has_uid3, uid3, gemini, fixed_phase,
						 hops, n_hops, &seed, &phase);
		if (found == 0 && fixed_phase >= 0) {
			/* Fallback to free phase search in case SYNC fhss_idx was off by 1 hop. */
			found = seed_search_internal(uid4, search_uid5, version, has_uid4_top2,
						     has_uid3, uid3, gemini, -1,
						     hops, n_hops, &seed, &phase);
		}
		pthread_mutex_lock(&p->lock);

		l = &p->links[link_idx];
		if (l->gen != gen || l->state == LINK_FREE)
			return 0;
		l->searching = 0;
		if (found == 1 && l->state != LINK_LOCKED) {
			l->seed = seed;
			l->has_seed = 1;
			l->uid4 = (uint8_t)((seed >> 8) & 0xFFu);
			l->has_uid4_top2 = 1;
			l->uid3 = (uint8_t)((seed >> 16) & 0xFFu);
			l->has_uid3 = 1;
			elrs_fhss_generate_ver(seed, l->version, l->fhss_seq);
			l->fhss_phase = phase;
			l->state = LINK_LOCKED;
			p->n_locked++;
			emit_lock_event(p, l, m);
		} else if (found == 0 && l->n_hops >= need + 2) {
			/* Initial hop anchor may have been misaligned; clear and retry promptly on fresh hops. */
			l->n_hops = 0;
			l->has_hop_anchor = 0;
			l->has_sync_phase = 0;
			l->search_tried_hops = 0;
			l->state = LINK_DISCOVERING;
		}
	}
	return 1;
}

static void emit_packet_event(struct elrs_proto *p, struct elrs_link *l, const struct elrs_rx_meta *m,
			      const uint8_t *bytes, int len, const char *dir, const char *ptype,
			      const char *extra_json)
{
	char hex[32];
	char buf[1536];
	struct elrs_sb sb;

	hex_encode(bytes, len, hex);
	elrs_sb_init(&sb, buf, sizeof(buf));
	elrs_sb_printf(&sb,
		       "{\"event\":\"packet\",\"t_ns\":%llu,\"uid\":\"%02x%02x\",\"seed\":\"%08x\","
		       "\"version\":%d,\"rate\":\"%s\",\"modem\":\"%s\",\"channel\":%d,"
		       "\"freq_mhz\":%.1f,\"dir\":\"%s\",\"type\":\"%s\",\"state\":\"%s\","
		       "\"rssi_dbfs\":%.1f,\"snr_db\":%.1f,\"cfo_hz\":%.0f,\"raw\":\"%s\"",
		       (unsigned long long)m->t_ns, l->uid4, l->uid5, l->has_seed ? l->seed : 0u,
		       l->version, elrs_rates[l->rate_id].name,
		       l->modem == ELRS_MODEM_FLRC ? "flrc" : (l->modem == ELRS_MODEM_GFSK ? "gfsk" : "lora"),
		       m->channel, elrs_channel_hz(m->channel) / 1e6,
		       dir, ptype, state_name(l->state),
		       (double)m->rssi_dbfs, (double)m->snr_db, (double)m->cfo_hz, hex);

	if (m->have_dbm)
		elrs_sb_printf(&sb, ",\"rssi_dbm\":%.1f", (double)m->rssi_dbm);
	if (l->has_nonce)
		elrs_sb_printf(&sb, ",\"nonce\":%u", (unsigned)l->last_nonce);
	if (extra_json && extra_json[0])
		elrs_sb_printf(&sb, ",%s", extra_json);
	append_gps_json(&sb, m);
	elrs_sb_puts(&sb, "}");
	emit_json(p, sb.buf, sb.len);
}

/* Decode an authenticated packet for `l` (direction already determined: is_downlink 0 or 1). */
static void process_link_packet(struct elrs_proto *p, struct elrs_link *l, const uint8_t *bytes, int len,
				const struct elrs_rx_meta *m, int is_downlink, uint8_t nonce, int have_nonce,
				struct elrs_tlm_req *tlm_req)
{
	uint8_t ptype = bytes[0] & 0x03u;
	char extra[384] = "";
	const char *dir_s = is_downlink ? "dl" : "ul";
	const char *type_s = "unknown";

	if (m->sample >= l->last_sample) {
		l->last_sample = m->sample;
		l->last_channel = m->channel;
		l->last_rssi_dbm = m->have_dbm ? m->rssi_dbm : m->rssi_dbfs;
		l->last_snr_db = m->snr_db;
	}
	l->pkt_count++;
	p->n_packets++;

	if (have_nonce && (m->sample >= l->last_tx_sample || !l->has_nonce)) {
		l->last_nonce = nonce;
		l->has_nonce = 1;
	}

	if (!is_downlink) {
		if (m->sample >= l->last_tx_sample || !l->last_tx_sample) {
			l->last_tx_sample = m->sample;
			l->last_tx_channel = m->channel;
		}
		if (!record_hop_and_lock(p, l, m->channel, m->sample, m))
			return;

		if (ptype == 0) {		/* RCDATA */
			type_s = "RCDATA";
			/* ExpressLRS OTA_Channels_4x10 packs 4x10-bit channels LSB-first across 5 bytes. */
			uint16_t ch0 = (uint16_t)(bytes[1] | (((uint16_t)bytes[2] & 0x03u) << 8));
			uint16_t ch1 = (uint16_t)((bytes[2] >> 2) | (((uint16_t)bytes[3] & 0x0Fu) << 6));
			uint16_t ch2 = (uint16_t)((bytes[3] >> 4) | (((uint16_t)bytes[4] & 0x3Fu) << 4));
			uint16_t ch3 = (uint16_t)((bytes[4] >> 6) | ((uint16_t)bytes[5] << 2));
			int arm, tlm_ack;

			if (len == 13) {
				/* OTA_Packet8_s::rc: [type:2, tlmAck:1, uplinkPwr:3, isHighAux:1, ch4/isArmed:1]. */
				tlm_ack = (bytes[0] >> 2) & 1;
				arm = (bytes[0] >> 7) & 1;
			} else {
				/* OTA_Packet4_s::rc: bytes[6] = [switches:7, ch4/isArmed:1]. */
				arm = (bytes[6] >> 7) & 1;
				tlm_ack = (bytes[6] >> 6) & 1;
			}

			l->armed = arm;
			if (m->sample > l->last_rc_emit_sample)
				l->last_rc_emit_sample = m->sample;
			snprintf(extra, sizeof(extra),
				 "\"rc\":{\"ch\":[%u,%u,%u,%u],\"armed\":%s,\"tlm_ack\":%d}",
				 (unsigned)ch0, (unsigned)ch1, (unsigned)ch2, (unsigned)ch3,
				 arm ? "true" : "false", tlm_ack);
		} else if (ptype == 1) {	/* DATA / MSP */
			type_s = (l->version == 3) ? "MSP" : "DATA";
		} else if (ptype == 2) {	/* SYNC */
			type_s = "SYNC";
			uint8_t fhss_idx = bytes[1];
			uint8_t sync_nonce = bytes[2];

			l->last_nonce = sync_nonce;
			l->has_nonce = 1;
			if (fhss_idx < ELRS_FHSS_LEN && l->n_hops > 0) {
				int cur_delta = l->hops[l->n_hops - 1].hop_delta;
				int p0 = ((int)fhss_idx - cur_delta) % ELRS_FHSS_LEN;

				if (p0 < 0)
					p0 += ELRS_FHSS_LEN;
				l->has_sync_phase = 1;
				l->sync_phase_at_hop0 = p0;
			}
			if (l->version == 3) {
				uint8_t meta = bytes[3];
				int sw_enc = (meta >> 7) & 1;
				int tlm_idx = (meta >> 4) & 7;
				int rate_idx = meta & 0x0F;
				int sync_rate = find_rate_by_sync(l->modem, 3, rate_idx);

				if (sync_rate >= 0) {
					l->rate_confirmed = 1;
					if (sync_rate != l->rate_id) {
						l->rate_id = sync_rate;
						if (l->state != LINK_LOCKED) {
							l->n_hops = 0;
							l->has_hop_anchor = 0;
							l->has_sync_phase = 0;
							l->search_tried_hops = 0;
						}
					}
				}
				l->switch_mode = sw_enc;
				l->tlm_denom = tlm_ratio_table[tlm_idx];
				l->uid3 = bytes[4];
				l->has_uid3 = 1;
				l->uid4 = bytes[5];
				l->has_uid4_top2 = 1;
				l->uid5_tx = bytes[6];
				l->has_uid5_tx = 1;
				snprintf(extra, sizeof(extra),
					 "\"sync\":{\"fhss_idx\":%u,\"nonce\":%u,\"tlm_denom\":%d,"
					 "\"rate_idx\":%d,\"uid3\":\"%02x\",\"uid4\":\"%02x\",\"uid5_tx\":\"%02x\"}",
					 (unsigned)fhss_idx, (unsigned)sync_nonce, l->tlm_denom,
					 rate_idx, bytes[4], bytes[5], bytes[6]);
			} else {
				uint8_t rf_enum = bytes[3];
				uint8_t flags = bytes[4];
				int sw_enc = (flags >> 7) & 1;
				int tlm_idx = (flags >> 4) & 7;
				int sync_rate = find_rate_by_sync(l->modem, 4, (int)rf_enum);

				if (sync_rate >= 0) {
					l->rate_confirmed = 1;
					if (sync_rate != l->rate_id) {
						l->rate_id = sync_rate;
						if (l->state != LINK_LOCKED) {
							l->n_hops = 0;
							l->has_hop_anchor = 0;
							l->has_sync_phase = 0;
							l->search_tried_hops = 0;
						}
					}
				}
				l->switch_mode = sw_enc;
				l->tlm_denom = tlm_ratio_table[tlm_idx];
				l->gemini_mode = (flags >> 3) & 1;
				l->ota_protocol = (flags >> 1) & 3;
				l->uid4 = bytes[5];
				l->has_uid4_top2 = 1;
				l->uid5_tx = bytes[6];
				l->has_uid5_tx = 1;
				snprintf(extra, sizeof(extra),
					 "\"sync\":{\"fhss_idx\":%u,\"nonce\":%u,\"tlm_denom\":%d,"
					 "\"rf_enum\":%u,\"gemini\":%s,\"ota_proto\":\"%s\","
					 "\"uid4\":\"%02x\",\"uid5_tx\":\"%02x\"}",
					 (unsigned)fhss_idx, (unsigned)sync_nonce, l->tlm_denom,
					 (unsigned)rf_enum, l->gemini_mode ? "true" : "false",
					 l->ota_protocol == 1 ? "mavlink" : "crsf", bytes[5], bytes[6]);
			}
			/* Re-attempt lock immediately now that SYNC gave uid4/uid3. */
			if (l->state != LINK_LOCKED) {
				l->search_tried_hops = 0;
				if (!record_hop_and_lock(p, l, m->channel, m->sample, m))
					return;
			}
		}

		/* If this uplink packet falls on a telemetry slot, request a targeted follow-up window
		 * on the same channel immediately after TX ends (for weak quad telemetry). */
		if (tlm_req && l->tlm_denom > 0 && l->has_nonce && (l->last_nonce % l->tlm_denom) == 0) {
			const struct elrs_rate_info *ri = &elrs_rates[l->rate_id];
			int64_t toa_s = (int64_t)llround((double)ri->toa_us * 1e-6 * p->fs);
			int64_t margin_s = (int64_t)llround(400e-6 * p->fs);

			tlm_req->valid = 1;
			tlm_req->channel = m->channel;
			tlm_req->rate_id = l->rate_id;
			tlm_req->first_sample = m->end_sample;
			tlm_req->last_sample = m->end_sample + toa_s + 2 * margin_s;
		}
	} else {
		/* Downlink (RX -> TX): LINKSTATS and/or StubbornSender DATA.
		 * OTA_LinkStats_s layout (both 3.x and 4.x): [rssi1:7|ant:1, rssi2:7|mm:1, lq:7|flag:1, int8 snr]. */
		l->tlm_count++;
		p->n_tlm++;
		/* Track actual downlink slot cadence (e.g. 1:2 MAVLink even if SYNC advertises 1:16/1:64)
		 * so --mode tlm keeps 100% of DL telemetry slots while shedding UL RCDATA. */
		{
			const struct elrs_rate_info *ri = &elrs_rates[l->rate_id];
			double slot_s = (double)ri->interval_us * 1e-6 * p->fs;

			if (l->has_dl && m->sample > l->last_dl_sample) {
				double sf = (double)(m->sample - l->last_dl_sample) / slot_s;
				int ks = (int)llround(sf);

				if (ks >= 2 && ks <= 128 && fabs(sf - (double)ks) < 0.25) {
					/* Valid ExpressLRS TLM periods are powers of 2: 2,4,8,16,32,64,128. */
					int is_pow2 = (ks & (ks - 1)) == 0;

					if (is_pow2 && (!l->obs_tlm_denom || ks < l->obs_tlm_denom)) {
						l->obs_tlm_denom = ks;
						l->dl_grid_hits = 1;
					} else if (l->obs_tlm_denom > 0 && (ks % l->obs_tlm_denom) == 0) {
						if (l->dl_grid_hits < 16)
							l->dl_grid_hits++;
						if (l->dl_grid_hits >= 3)
							l->dl_grid_locked = 1;
					}
				}
			}
			if (!l->has_dl || m->sample > l->last_dl_sample)
				l->last_dl_sample = m->sample;
			if (!l->has_dl) {
				l->has_dl = 1;
				l->dl_probe_until = m->sample + (int64_t)llround(0.35 * p->fs);
			}
			/* Keep locked-link crystal drift synced on DL hops too when UL is shed in mode=tlm. */
			if (l->state == LINK_LOCKED) {
				double hop_s = slot_s * (double)ri->hop_interval;
				double h = (double)(m->sample - l->base_sample) / hop_s;
				double frac = h - floor(h);

				if (frac < 0.15 || frac > 0.85) {
					double err = (h - round(h)) * hop_s;

					if (fabs(err) < 0.15 * hop_s)
						l->base_sample += (int64_t)llround(0.1 * err);
				}
			}
		}
		if (l->version == 3) {
			if (len == 13) {
				/* ELRS 3.x OTA8: bytes[0] = [type:2, containsLinkStats:1, packageIndex:5]. */
				int has_ls = (bytes[0] >> 2) & 1;
				uint8_t pkg = (bytes[0] >> 3) & 0x1Fu;

				if (has_ls) {
					type_s = "LINKSTATS";
					l->link_uplink_rssi1 = -(int)(bytes[1] & 0x7Fu);
					l->link_uplink_rssi2 = -(int)(bytes[2] & 0x7Fu);
					l->link_uplink_lq = (int)(bytes[3] & 0x7Fu);
					l->link_uplink_snr = (int)(int8_t)bytes[4];
					l->has_linkstats = 1;
					snprintf(extra, sizeof(extra),
						 "\"linkstats\":{\"ul_rssi1\":%d,\"ul_rssi2\":%d,\"ul_snr\":%d,"
						 "\"ul_lq\":%d,\"ant\":%d,\"model_match\":%d,\"folded_pkg\":%u}",
						 l->link_uplink_rssi1, l->link_uplink_rssi2,
						 l->link_uplink_snr, l->link_uplink_lq,
						 (bytes[1] >> 7) & 1, (bytes[2] >> 7) & 1, (unsigned)pkg);
					stubborn_feed(p, l, m, pkg, bytes + 5, 6, 1);
				} else {
					type_s = "TLM_DATA";
					snprintf(extra, sizeof(extra), "\"tlm\":{\"pkg_idx\":%u,\"bytes\":10}",
						 (unsigned)pkg);
					stubborn_feed(p, l, m, pkg, bytes + 1, 10, 1);
				}
			} else {
				/* ELRS 3.x OTA4: bytes[1] = [type:2, packageIndex:6].
				 * ExpressLRS telemetry_protocol.h: ELRS_TELEMETRY_TYPE_LINK = 1,
				 * ELRS_TELEMETRY_TYPE_DATA = 2. */
				uint8_t sub = bytes[1] & 0x03u;
				uint8_t pkg = bytes[1] >> 2;

				if (sub == 1) {
					type_s = "LINKSTATS";
					l->link_uplink_rssi1 = -(int)(bytes[2] & 0x7Fu);
					l->link_uplink_rssi2 = -(int)(bytes[3] & 0x7Fu);
					l->link_uplink_lq = (int)(bytes[4] & 0x7Fu);
					l->link_uplink_snr = (int)(int8_t)bytes[5];
					l->has_linkstats = 1;
					snprintf(extra, sizeof(extra),
						 "\"linkstats\":{\"ul_rssi1\":%d,\"ul_rssi2\":%d,\"ul_snr\":%d,"
						 "\"ul_lq\":%d,\"ant\":%d,\"model_match\":%d}",
						 l->link_uplink_rssi1, l->link_uplink_rssi2,
						 l->link_uplink_snr, l->link_uplink_lq,
						 (bytes[2] >> 7) & 1, (bytes[3] >> 7) & 1);
				} else if (sub == 2) {
					type_s = "TLM_DATA";
					snprintf(extra, sizeof(extra), "\"tlm\":{\"pkg_idx\":%u,\"bytes\":5}",
						 (unsigned)pkg);
					stubborn_feed(p, l, m, pkg, bytes + 2, 5, 0);
				} else {
					type_s = "TLM_OTHER";
				}
			}
		} else {
			/* ELRS 4.x downlink: type 0b00 = LINKSTATS (+ folded payload), 0b01 = DATA. */
			if (len == 13) {
				uint8_t pkg = (bytes[0] >> 3) & 0x1Fu;

				if (ptype == 0) {
					type_s = "LINKSTATS";
					l->link_uplink_rssi1 = -(int)(bytes[1] & 0x7Fu);
					l->link_uplink_rssi2 = -(int)(bytes[2] & 0x7Fu);
					l->link_uplink_lq = (int)(bytes[3] & 0x7Fu);
					l->link_uplink_snr = (int)(int8_t)bytes[4];
					l->has_linkstats = 1;
					snprintf(extra, sizeof(extra),
						 "\"linkstats\":{\"ul_rssi1\":%d,\"ul_rssi2\":%d,\"ul_snr\":%d,"
						 "\"ul_lq\":%d,\"ant\":%d,\"folded_pkg\":%u}",
						 l->link_uplink_rssi1, l->link_uplink_rssi2,
						 l->link_uplink_snr, l->link_uplink_lq,
						 (bytes[1] >> 7) & 1, (unsigned)pkg);
					stubborn_feed(p, l, m, pkg, bytes + 5, 6, 1);
				} else {
					type_s = "TLM_DATA";
					snprintf(extra, sizeof(extra), "\"tlm\":{\"pkg_idx\":%u,\"bytes\":10}",
						 (unsigned)pkg);
					stubborn_feed(p, l, m, pkg, bytes + 1, 10, 1);
				}
			} else {
				uint8_t pkg = bytes[1] & 0x7Fu;

				if (ptype == 0) {
					type_s = "LINKSTATS";
					l->link_uplink_rssi1 = -(int)(bytes[2] & 0x7Fu);
					l->link_uplink_rssi2 = -(int)(bytes[3] & 0x7Fu);
					l->link_uplink_lq = (int)(bytes[4] & 0x7Fu);
					l->link_uplink_snr = (int)(int8_t)bytes[5];
					l->has_linkstats = 1;
					snprintf(extra, sizeof(extra),
						 "\"linkstats\":{\"ul_rssi1\":%d,\"ul_rssi2\":%d,\"ul_snr\":%d,"
						 "\"ul_lq\":%d,\"ant\":%d,\"folded_pkg\":%u}",
						 l->link_uplink_rssi1, l->link_uplink_rssi2,
						 l->link_uplink_snr, l->link_uplink_lq,
						 (bytes[2] >> 7) & 1, (unsigned)pkg);
					if (pkg > 0)
						stubborn_feed(p, l, m, pkg, bytes + 6, 1, 0);
				} else {
					type_s = "TLM_DATA";
					snprintf(extra, sizeof(extra), "\"tlm\":{\"pkg_idx\":%u,\"bytes\":5}",
						 (unsigned)pkg);
					stubborn_feed(p, l, m, pkg, bytes + 2, 5, 0);
				}
			}
		}
	}

	emit_packet_event(p, l, m, bytes, len, dir_s, type_s, extra);
}

/* Try to match a LoRa packet against existing links, SYNC packets, or discovery candidates. */
static void feed_lora_locked(struct elrs_proto *p, const struct elrs_lora_pkt *pkt, const struct elrs_rx_meta *m,
			     struct elrs_tlm_req *tlm_req)
{
	expire_links_locked(p, m->sample);
	int is_ota8 = (pkt->len == 13);
	uint16_t crc_mask = is_ota8 ? 0xFFFFu : ELRS_CRC14_MASK;
	uint16_t init_val = is_ota8 ? elrs_crc16_recover_init(pkt->bytes, pkt->len)
				    : elrs_crc14_recover_init(pkt->bytes, pkt->len);
	uint8_t ptype = pkt->bytes[0] & 0x03u;
	const struct elrs_rate_info *ri = &elrs_rates[pkt->rate_id];

	/* 1. Match existing 3.x links (exact 14-bit OTA4 or 16-bit OTA8 CRC initializer match). */
	for (int i = 0; i < MAX_LINKS; i++) {
		struct elrs_link *l = &p->links[i];

		if (l->state == LINK_FREE || l->version != 3 || l->rate_id != pkt->rate_id)
			continue;
		if (l->crc_init == init_val) {
			int is_dl = (ptype == 3);

			process_link_packet(p, l, pkt->bytes, pkt->len, m, is_dl, 0, 0, tlm_req);
			return;
		}
	}

	/* 2. Match existing 4.x links:
	 *    SYNC uses nonce = 0 (init_val == crc_init);
	 *    non-SYNC uses init_val ^ crc_init == nonce (< 256). */
	for (int i = 0; i < MAX_LINKS; i++) {
		struct elrs_link *l = &p->links[i];

		if (l->state == LINK_FREE || l->version != 4 || l->rate_id != pkt->rate_id)
			continue;
		uint16_t diff = (uint16_t)(init_val ^ l->crc_init);

		if (diff < 256u) {
			uint8_t nonce = (uint8_t)diff;
			double dt_us = (double)(m->sample - l->last_tx_sample) / p->fs * 1e6;
			int same_tx_ch = (m->channel == l->last_tx_channel) ||
					 (l->gemini_mode && abs(m->channel - l->last_tx_channel) == ELRS_SYNC_CH);
			int is_dl = (same_tx_ch && dt_us > 100.0 &&
				     dt_us < (double)(ri->toa_us + 2500) &&
				     l->has_nonce && nonce == l->last_nonce && ptype <= 1);
			int on_sync4 = (m->channel == ELRS_SYNC_CH) || (m->channel == 0);

			if (ptype == 2 && on_sync4 && diff == 0) {
				process_link_packet(p, l, pkt->bytes, pkt->len, m, 0, pkt->bytes[2], 1, tlm_req);
				return;
			}
			/* Sanity check nonce progression if we already know last_nonce. */
			if (is_dl) {
				process_link_packet(p, l, pkt->bytes, pkt->len, m, 1, nonce, 1, tlm_req);
				return;
			}
			if (l->has_nonce) {
				double steps = (double)(m->sample - l->last_tx_sample) / p->fs * 1e6 /
					       (double)ri->interval_us;
				int exp_steps = (int)llround(steps);
				uint8_t exp_nonce = (uint8_t)((l->last_nonce + exp_steps) & 0xFF);
				int err = (int)(uint8_t)(nonce - exp_nonce);

				if (err > 128)
					err -= 256;
				if (abs(err) <= 2 || fabs(steps) > 500.0) {
					process_link_packet(p, l, pkt->bytes, pkt->len, m, 0, nonce, 1, tlm_req);
					return;
				}
			} else {
				process_link_packet(p, l, pkt->bytes, pkt->len, m, 0, nonce, 1, tlm_req);
				return;
			}
		}
	}

	/* Do not create new links/candidates from packets with uncorrectable Hamming(8,4) 2-bit errors!
	 * (Corrupted copies of a static RC payload otherwise recover identical bogus CRC initializers.) */
	if (pkt->fec_uncorr > 0)
		return;

	/* 3. Direct discovery via SYNC packet on sync channel (41/1 for v3, 40/0 for v4). */
	int on_sync_v3 = (m->channel == ELRS_SYNC_CH_V3 || m->channel == (ELRS_SYNC_CH_V3 - ELRS_SYNC_CH));
	int on_sync_v4 = (m->channel == ELRS_SYNC_CH || m->channel == 0);

	if (ptype == 2 && (on_sync_v3 || on_sync_v4) && pkt->bytes[1] < ELRS_FHSS_LEN) {
		uint8_t u4 = pkt->bytes[5], u5_tx = pkt->bytes[6];
		uint16_t exp3 = (uint16_t)((((uint16_t)u4 << 8) | u5_tx) ^ 3u) & crc_mask;
		uint16_t exp4 = (uint16_t)((((uint16_t)u4 << 8) | u5_tx) ^ (4u << 8)) & crc_mask;
		int is_v3 = on_sync_v3 && (((init_val ^ exp3) & ~0x3Fu) == 0);
		int is_v4 = on_sync_v4 && (((init_val ^ exp4) & ~0x3Fu) == 0);

		if (is_v3 || is_v4) {
			struct elrs_link *l = alloc_link(p, m->sample);

			l->state = LINK_DISCOVERING;
			l->version = is_v4 ? 4 : 3;
			l->modem = ELRS_MODEM_LORA;
			l->rate_id = pkt->rate_id;
			l->crc_init = init_val;
			l->crc_mask = crc_mask;
			l->uid4 = u4;
			l->has_uid4_top2 = 1;
			l->uid5 = is_v4 ? (uint8_t)(init_val & 0xFFu) : (uint8_t)((init_val ^ 3u) & 0xFFu);
			l->tlm_denom = ri->default_tlm;
			process_link_packet(p, l, pkt->bytes, pkt->len, m, 0, pkt->bytes[2], 1, tlm_req);
			return;
		}
	}

	/* 4. Blind discovery from non-SYNC packets (no sync packet needed! brief §1.4):
	 *    Compare recovered init_val against recent candidates at the same rate (order-independent
	 *    so multi-worker out-of-order completions still discover and lock cleanly). */
	for (int i = 0; i < MAX_CANDS; i++) {
		struct disc_cand *c = &p->cands[i];

		if (!c->used || c->rate_id != pkt->rate_id)
			continue;
		double signed_dt_us = (double)(m->sample - c->sample) / p->fs * 1e6;
		double dt_us = fabs(signed_dt_us);

		if (dt_us > 1000000.0)
			continue;
		uint16_t x = (uint16_t)(init_val ^ c->init_val);

		/* Simultaneous Gemini partner on (ch +/- 40) within < 0.35 * interval_us (max 1.5 ms):
		 * flag gemini_mode on candidate without misclassifying a 4.x same-nonce Gemini pair as 3.x! */
		double gem_us = (double)ri->interval_us * 0.35;

		if (gem_us > 1500.0)
			gem_us = 1500.0;
		if (x == 0 && dt_us < gem_us && abs(m->channel - c->channel) == ELRS_SYNC_CH) {
			c->gemini = 1;
			return;
		}
		if (dt_us <= 100.0)
			continue;

		if (x == 0) {
			/* Identical init across two time-separated packets -> ELRS 3.x! */
			struct elrs_link *l = alloc_link(p, m->sample);

			l->state = LINK_DISCOVERING;
			l->version = 3;
			l->modem = ELRS_MODEM_LORA;
			l->rate_id = pkt->rate_id;
			l->crc_init = init_val;
			l->crc_mask = crc_mask;
			l->uid4 = is_ota8 ? (uint8_t)((init_val >> 8) & 0xFFu)
					  : (uint8_t)((init_val >> 8) & 0x3Fu);
			l->has_uid4_top2 = is_ota8 ? 1 : 0;
			l->uid5 = (uint8_t)((init_val ^ 3u) & 0xFFu);
			l->gemini_mode = c->gemini;
			l->tlm_denom = ri->default_tlm;
			/* Seed hop history with the first candidate observation (only if uplink). */
			if ((c->bytes[0] & 0x03u) != 3u) {
				l->base_sample = c->sample;
				l->last_hop_sample = c->sample;
				l->hops[0].hop_delta = 0;
				l->hops[0].channel = (uint8_t)c->channel;
				l->n_hops = 1;
			}
			c->used = 0;
			int is_dl = (ptype == 3);
			process_link_packet(p, l, pkt->bytes, pkt->len, m, is_dl, 0, 0, tlm_req);
			return;
		}
		if (x < 256u) {
			/* Low 8 bits differ -> test ELRS 4.x init ^ nonce hypothesis! */
			int k = (int)llround(dt_us / (double)ri->interval_us);
			int sk = signed_dt_us >= 0.0 ? k : -k;

			if (k >= 1 && k <= 255 && fabs(dt_us - (double)k * (double)ri->interval_us) < 600.0) {
				uint64_t new_mask[4] = { 0, 0, 0, 0 };
				int survivors = 0, last_n0 = 0;

				for (int n0 = 0; n0 < 256; n0++) {
					if (!((c->nonce_mask[n0 >> 6] >> (n0 & 63)) & 1ull))
						continue;
					int n1 = (n0 + sk) & 0xFF;

					if ((uint16_t)(n0 ^ n1) == x) {
						new_mask[n0 >> 6] |= 1ull << (n0 & 63);
						survivors++;
						last_n0 = n0;
					}
				}
				if (survivors > 0) {
					memcpy(c->nonce_mask, new_mask, sizeof(new_mask));
					c->obs_count++;
					/* Preserve intermediate hop observations for transition-anchored lock on promotion. */
					if (c->n_obs < 8 && c->obs_channels[c->n_obs - 1] != (uint8_t)m->channel) {
						c->obs_samples[c->n_obs] = m->sample;
						c->obs_channels[c->n_obs] = (uint8_t)m->channel;
						c->n_obs++;
					}
					/* Check if all surviving nonces yield the same base init (or 1 survivor). */
					int unique_base = 1;
					uint16_t base_init = (uint16_t)(c->init_val ^ (uint16_t)last_n0);

					for (int n0 = 0; n0 < 256; n0++) {
						if ((c->nonce_mask[n0 >> 6] >> (n0 & 63)) & 1ull) {
							if (((uint16_t)(c->init_val ^ (uint16_t)n0)) != base_init) {
								unique_base = 0;
								break;
							}
						}
					}
					if (unique_base) {
						uint8_t cur_nonce = (uint8_t)((last_n0 + sk) & 0xFF);
						struct elrs_link *l = alloc_link(p, m->sample);
						int64_t obs_s[8];
						uint8_t obs_c[8];
						int n_obs = c->n_obs;
						int gem = c->gemini;

						memcpy(obs_s, c->obs_samples, (size_t)n_obs * sizeof(obs_s[0]));
						memcpy(obs_c, c->obs_channels, (size_t)n_obs * sizeof(obs_c[0]));
						c->used = 0;
						/* Sort accumulated candidate observations chronologically before replay. */
						for (int a = 1; a < n_obs; a++) {
							int64_t ts = obs_s[a];
							uint8_t tc = obs_c[a];
							int b = a - 1;

							while (b >= 0 && obs_s[b] > ts) {
								obs_s[b + 1] = obs_s[b];
								obs_c[b + 1] = obs_c[b];
								b--;
							}
							obs_s[b + 1] = ts;
							obs_c[b + 1] = tc;
						}
						l->state = LINK_DISCOVERING;
						l->version = 4;
						l->modem = ELRS_MODEM_LORA;
						l->rate_id = pkt->rate_id;
						l->crc_init = base_init;
						l->crc_mask = crc_mask;
						/* 4.x: crc_init = ((uid4<<8)|uid5) ^ (4<<8) -> uid4 = (base_init>>8) ^ 4. */
						l->uid4 = is_ota8 ? (uint8_t)(((base_init >> 8) ^ 4u) & 0xFFu)
								  : (uint8_t)(((base_init >> 8) ^ 4u) & 0x3Fu);
						l->has_uid4_top2 = is_ota8 ? 1 : 0;
						l->uid5 = (uint8_t)(base_init & 0xFFu);
						l->gemini_mode = gem;
						l->tlm_denom = ri->default_tlm;
						for (int h = 0; h < n_obs; h++) {
							if (obs_s[h] != m->sample) {
								if (!record_hop_and_lock(p, l, obs_c[h], obs_s[h], m))
									return;
							}
						}
						process_link_packet(p, l, pkt->bytes, pkt->len, m, 0, cur_nonce, 1, tlm_req);
						return;
					}
					return;
				}
			}
		}
	}

	/* Store as a fresh discovery candidate. */
	struct disc_cand *c = &p->cands[p->cand_next++ % MAX_CANDS];

	memset(c, 0, sizeof(*c));
	c->used = 1;
	c->rate_id = pkt->rate_id;
	c->init_val = init_val;
	c->crc_mask = crc_mask;
	c->channel = m->channel;
	c->sample = m->sample;
	memcpy(c->bytes, pkt->bytes, (size_t)pkt->len);
	c->len = pkt->len;
	c->nonce_mask[0] = c->nonce_mask[1] = c->nonce_mask[2] = c->nonce_mask[3] = ~0ull;
	c->obs_count = 1;
	c->obs_samples[0] = m->sample;
	c->obs_channels[0] = (uint8_t)m->channel;
	c->n_obs = 1;
}

void elrs_proto_feed_lora(struct elrs_proto *p, const struct elrs_lora_pkt *pkt, const struct elrs_rx_meta *m,
			  struct elrs_tlm_req *tlm_req)
{
	if (tlm_req)
		tlm_req->valid = 0;
	pthread_mutex_lock(&p->lock);
	feed_lora_locked(p, pkt, m, tlm_req);
	pthread_mutex_unlock(&p->lock);
}

void elrs_proto_feed_flrc(struct elrs_proto *p, const struct elrs_flrc_pkt *pkt, const struct elrs_rx_meta *m,
			  struct elrs_tlm_req *tlm_req)
{
	if (tlm_req)
		tlm_req->valid = 0;
	pthread_mutex_lock(&p->lock);
	expire_links_locked(p, m->sample);

	/* LR1121 2.4 GHz GFSK 300 kbps (DK500 / K1000 / DK250):
	 * pkt->sync_word holds full 16-bit (uid4 << 8) | uid5 (so top 2 bits of uid4 are known ->
	 * fast 32k FHSS seed search!) and pkt->bytes holds the Hamming(7,4)-decoded 8-byte OTA4 payload. */
	if (pkt->is_gfsk) {
		uint8_t u4 = (uint8_t)((pkt->sync_word >> 8) & 0xFFu);
		uint8_t u5 = (uint8_t)(pkt->sync_word & 0xFFu);
		int ver = (pkt->crc_ok == 2) ? 4 : 3;
		uint16_t init14 = elrs_crc14_recover_init(pkt->bytes, 8);
		struct elrs_link *l = NULL;

		for (int i = 0; i < MAX_LINKS; i++) {
			if (p->links[i].state != LINK_FREE && p->links[i].modem == ELRS_MODEM_GFSK &&
			    p->links[i].uid4 == u4 && p->links[i].uid5 == u5 && p->links[i].version == ver) {
				l = &p->links[i];
				break;
			}
		}
		if (!l) {
			l = alloc_link(p, m->sample);
			l->state = LINK_DISCOVERING;
			l->version = ver;
			l->version_confirmed = 1;
			l->modem = ELRS_MODEM_GFSK;
			l->rate_id = ELRS_RATE_DK500;
			l->uid4 = u4;
			l->has_uid4_top2 = 1;
			l->uid5 = u5;
			l->crc_mask = ELRS_CRC14_MASK;
			l->crc_init = (ver == 4)
					  ? (uint16_t)((((uint16_t)u4 << 8) | u5) ^ (4u << 8)) & ELRS_CRC14_MASK
					  : (uint16_t)((((uint16_t)u4 << 8) | u5) ^ 3u) & ELRS_CRC14_MASK;
			l->tlm_denom = elrs_rates[l->rate_id].default_tlm;
		}
		uint8_t ptype = pkt->bytes[0] & 0x03u;
		int is_dl = 0, have_nonce = 0;
		uint8_t nonce = 0;

		if (ver == 3) {
			is_dl = (ptype == 3);
		} else {
			uint16_t diff = (uint16_t)(init14 ^ l->crc_init);

			if (diff < 256u) {
				nonce = (uint8_t)diff;
				have_nonce = 1;
				double dt_us = (double)(m->sample - l->last_tx_sample) / p->fs * 1e6;

				if (m->channel == l->last_tx_channel && dt_us > 50.0 && dt_us < 1200.0 &&
				    l->has_nonce && nonce == l->last_nonce && ptype <= 1)
					is_dl = 1;
			}
		}
		process_link_packet(p, l, pkt->bytes, 8, m, is_dl, nonce, have_nonce, tlm_req);
		pthread_mutex_unlock(&p->lock);
		return;
	}

	uint32_t seed = pkt->sync_word & 0x7fffffffu;
	struct elrs_link *l = NULL;

	for (int i = 0; i < MAX_LINKS; i++) {
		if (p->links[i].state != LINK_FREE && p->links[i].modem == ELRS_MODEM_FLRC &&
		    p->links[i].has_seed && p->links[i].seed == seed) {
			l = &p->links[i];
			break;
		}
	}
	if (!l) {
		l = alloc_link(p, m->sample);
		l->state = LINK_DISCOVERING;
		l->modem = ELRS_MODEM_FLRC;
		l->rate_id = ELRS_RATE_F1000;
		l->seed = seed;
		l->flrc_sync_word = pkt->sync_word;
		l->has_seed = 1;
		l->uid3 = (uint8_t)((seed >> 16) & 0xFFu);
		l->has_uid3 = 1;
		l->uid4 = (uint8_t)((seed >> 8) & 0xFFu);
		l->has_uid4_top2 = 1;
		/* Determine 3.x vs 4.x from inner CRC14 if decoded, default 3.x otherwise. */
		l->version = 3;
		if (pkt->decoded) {
			uint16_t init14 = elrs_crc14_recover_init(pkt->bytes, 8);
			uint16_t seed16 = (uint16_t)(seed & 0xFFFFu);

			if (init14 != (seed16 & ELRS_CRC14_MASK) &&
			    ((init14 ^ ((seed16 ^ 0x0404u) & ELRS_CRC14_MASK)) < 256u))
				l->version = 4;
			l->version_confirmed = 1;
		}
		l->uid5 = (uint8_t)((seed & 0xFFu) ^ (uint8_t)l->version);
		l->crc_mask = ELRS_CRC14_MASK;
		l->crc_init = (l->version == 4)
				  ? (uint16_t)((((uint16_t)l->uid4 << 8) | l->uid5) ^ (4u << 8)) & ELRS_CRC14_MASK
				  : (uint16_t)((((uint16_t)l->uid4 << 8) | l->uid5) ^ 3u) & ELRS_CRC14_MASK;
		l->tlm_denom = elrs_rates[l->rate_id].default_tlm;
	} else {
		if (!l->flrc_sync_word)
			l->flrc_sync_word = pkt->sync_word;
		/* If link was created from an undecoded sync hit, confirm 3.x vs 4.x on first decoded packet. */
		if (pkt->decoded && !l->version_confirmed) {
			uint16_t init14 = elrs_crc14_recover_init(pkt->bytes, 8);
			uint16_t seed16 = (uint16_t)(seed & 0xFFFFu);

			if (init14 != (seed16 & ELRS_CRC14_MASK) &&
			    ((init14 ^ ((seed16 ^ 0x0404u) & ELRS_CRC14_MASK)) < 256u)) {
				l->version = 4;
				l->uid5 = (uint8_t)((seed & 0xFFu) ^ 4u);
				l->crc_init = (uint16_t)((((uint16_t)l->uid4 << 8) | l->uid5) ^ (4u << 8)) & ELRS_CRC14_MASK;
			}
			l->version_confirmed = 1;
		}
	}

	/* Distinguish F500 (2000 us inter-packet on same channel) from F1000/D500/D250 (1000 us)
	 * even before a SYNC packet arrives. Reset hop anchor so base_sample re-locks cleanly. */
	if (!l->rate_confirmed && l->rate_id == ELRS_RATE_F1000 && l->last_tx_sample > 0 &&
	    m->channel == l->last_tx_channel) {
		double dt_us = (double)(m->sample - l->last_tx_sample) / p->fs * 1e6;

		if (dt_us >= 1700.0 && dt_us <= 2300.0) {
			l->rate_id = ELRS_RATE_F500;
			l->state = LINK_DISCOVERING;
			l->n_hops = 0;
			l->has_hop_anchor = 0;
			l->search_tried_hops = 0;
		}
	}

	if (!pkt->decoded) {
		/* Detection-only FLRC event: sync word recovered -> full seed known even without FEC. */
		if (m->sample >= l->last_sample) {
			l->last_sample = m->sample;
			l->last_channel = m->channel;
		}
		if (m->sample >= l->last_tx_sample || !l->last_tx_sample) {
			l->last_tx_sample = m->sample;
			l->last_tx_channel = m->channel;
		}
		l->pkt_count++;
		p->n_packets++;
		if (record_hop_and_lock(p, l, m->channel, m->sample, m)) {
			char extra[128];

			snprintf(extra, sizeof(extra), "\"flrc_sync\":\"%08x\",\"decoded\":false", pkt->sync_word);
			emit_packet_event(p, l, m, pkt->bytes, 0, "ul", "FLRC_DETECT", extra);
		}
		pthread_mutex_unlock(&p->lock);
		return;
	}

	uint8_t ptype = pkt->bytes[0] & 0x03u;
	uint16_t init14 = elrs_crc14_recover_init(pkt->bytes, 8);
	int is_dl = 0;
	uint8_t nonce = 0;
	int have_nonce = 0;

	if (l->version == 3) {
		is_dl = (ptype == 3);
	} else {
		uint16_t diff = (uint16_t)(init14 ^ l->crc_init);

		if (diff < 256u) {
			nonce = (uint8_t)diff;
			have_nonce = 1;
			double dt_us = (double)(m->sample - l->last_tx_sample) / p->fs * 1e6;

			if (m->channel == l->last_tx_channel && dt_us > 50.0 && dt_us < 1200.0 &&
			    l->has_nonce && nonce == l->last_nonce && ptype <= 1)
				is_dl = 1;
		}
	}
	process_link_packet(p, l, pkt->bytes, 8, m, is_dl, nonce, have_nonce, tlm_req);
	pthread_mutex_unlock(&p->lock);
}

/* Scheduling predicate under telemetry-only / shedding mode:
 * Keep telemetry slots (learned DL grid + non-Gemini single-channel DL), sync channel visits
 * (ch 40/41), ~3 RC/s trickle per locked link, and all bursts from unlocked / unknown links. */
int elrs_proto_should_decode_ex(struct elrs_proto *p, int channel, int64_t sample, int tlm_only,
				int is_gemini_pair)
{
	if (!tlm_only)
		return 1;
	if (channel == ELRS_SYNC_CH || channel == ELRS_SYNC_CH_V3)
		return 1;

	int matched_locked = 0;
	int want = 0;

	pthread_mutex_lock(&p->lock);
	for (int i = 0; i < MAX_LINKS; i++) {
		struct elrs_link *l = &p->links[i];

		if (l->state != LINK_LOCKED)
			continue;
		if ((double)(sample - l->last_sample) / p->fs > LINK_EXPIRE_S)
			continue;
		const struct elrs_rate_info *ri = &elrs_rates[l->rate_id];
		double slot_s = (double)ri->interval_us * 1e-6 * p->fs;
		double hop_s = slot_s * (double)ri->hop_interval;
		double h_f = (double)(sample - l->base_sample) / hop_s;
		double frac = h_f - floor(h_f);
		int h0 = (int)floor(h_f + 0.15);
		int is_match = 0;

		for (int dh = -1; dh <= 1 && !is_match; dh++) {
			if (dh == -1 && frac > 0.35)
				continue;
			if (dh == 1 && frac < 0.50)
				continue;
			int idx = (l->fhss_phase + h0 + dh) % ELRS_FHSS_LEN;

			if (idx < 0)
				idx += ELRS_FHSS_LEN;
			int exp_ch = l->fhss_seq[idx];

			if (channel == exp_ch || (l->gemini_mode && channel == elrs_gemini_ch(exp_ch)))
				is_match = 1;
		}
		if (!is_match)
			continue;
		matched_locked = 1;
		/* Priority links always decode; otherwise ~3 RC/s trickle for health/armed/drift. */
		if (l->priority > 0) {
			want = 1;
			break;
		}
		if ((double)(sample - l->last_rc_emit_sample) / p->fs >= 0.333) {
			want = 1;
			break;
		}
		/* Simultaneous Gemini TX pair is guaranteed uplink RCDATA -> shed in tlm mode! */
		if (is_gemini_pair)
			continue;
		/* If we learned the exact periodic DL slot grid (and saw DL recently), decode ONLY
		 * bursts aligned to that DL slot grid — cuts non-Gemini UL CPU by 2x..16x with 0 DL loss! */
		if (l->dl_grid_locked && l->obs_tlm_denom >= 2 &&
		    (double)(sample - l->last_dl_sample) / p->fs < 2.0) {
			double sf = (double)(sample - l->last_dl_sample) / slot_s;
			int64_t ks = llround(sf);
			int mod = (int)(ks % l->obs_tlm_denom);

			if (mod < 0)
				mod += l->obs_tlm_denom;
			if (fabs(sf - (double)ks) <= 0.35 && mod == 0) {
				want = 1;
				break;
			}
			continue;
		}
		/* If DL grid went stale (e.g., radio changed TLM ratio), unlock grid to re-probe. */
		if (l->dl_grid_locked && (double)(sample - l->last_dl_sample) / p->fs >= 2.0) {
			l->dl_grid_locked = 0;
			l->obs_tlm_denom = 0;
			l->dl_grid_hits = 0;
		}
		/* On a locked Gemini link, single-channel bursts (is_gemini_pair == 0) are DL telemetry! */
		if (l->gemini_mode) {
			want = 1;
			break;
		}
		/* While actively probing a newly-seen non-Gemini DL stream, decode briefly to lock grid. */
		if (l->has_dl && sample <= l->dl_probe_until) {
			want = 1;
			break;
		}
		if (l->tlm_denom > 0 && l->has_nonce) {
			int pkt_delta = (int)llround((double)(sample - l->last_tx_sample) / slot_s);
			int est_nonce = (l->last_nonce + pkt_delta) & 0xFF;

			if ((est_nonce % l->tlm_denom) == 0) {
				want = 1;
				break;
			}
		}
	}
	pthread_mutex_unlock(&p->lock);
	/* Unknown channel (not owned by a locked link) -> allow discovery. */
	return matched_locked ? want : 1;
}

int elrs_proto_should_decode(struct elrs_proto *p, int channel, int64_t sample, int tlm_only)
{
	return elrs_proto_should_decode_ex(p, channel, sample, tlm_only, 0);
}

int elrs_proto_match_locked(struct elrs_proto *p, int channel, int64_t sample,
			    int *out_has_lora, int *out_has_flrc, unsigned int *out_lora_mask,
			    int *out_any_locked)
{
	int matched = 0, any_locked = 0, has_lora = 0, has_flrc = 0;
	unsigned int lora_mask = 0;

	pthread_mutex_lock(&p->lock);
	for (int i = 0; i < MAX_LINKS; i++) {
		struct elrs_link *l = &p->links[i];

		if (l->state != LINK_LOCKED)
			continue;
		if ((double)(sample - l->last_sample) / p->fs > LINK_EXPIRE_S)
			continue;
		any_locked = 1;
		const struct elrs_rate_info *ri = &elrs_rates[l->rate_id];
		double hop_s = (double)ri->interval_us * (double)ri->hop_interval * 1e-6 * p->fs;
		double h_f = (double)(sample - l->base_sample) / hop_s;
		double frac = h_f - floor(h_f);
		/* ExpressLRS advances FHSSptr on (OtaNonce + 1) % hop_interval == 0, so the final
		 * downlink slot of a hop (e.g. slot 3 at frac ≈ 0.70 on 100Hz Full 1:2 TLM) already
		 * transmits on hop + 1! Check dh = +1 whenever frac >= 0.50 and dh = -1 when <= 0.35. */
		int h0 = (int)floor(h_f + 0.15);
		int is_match = 0;

		for (int dh = -1; dh <= 1 && !is_match; dh++) {
			if (dh == -1 && frac > 0.35)
				continue;
			if (dh == 1 && frac < 0.50)
				continue;
			int idx = (l->fhss_phase + h0 + dh) % ELRS_FHSS_LEN;

			if (idx < 0)
				idx += ELRS_FHSS_LEN;
			int exp_ch = l->fhss_seq[idx];

			if (channel == exp_ch || (l->gemini_mode && channel == elrs_gemini_ch(exp_ch)))
				is_match = 1;
		}
		if (!is_match)
			continue;
		matched = 1;
		if (l->modem == ELRS_MODEM_LORA) {
			has_lora = 1;
			lora_mask |= (1u << l->rate_id);
		} else {
			has_flrc = 1;
		}
	}
	pthread_mutex_unlock(&p->lock);
	if (out_has_lora)
		*out_has_lora = has_lora;
	if (out_has_flrc)
		*out_has_flrc = has_flrc;
	if (out_lora_mask)
		*out_lora_mask = lora_mask;
	if (out_any_locked)
		*out_any_locked = any_locked;
	return matched;
}

int elrs_proto_known_flrc_syncs(struct elrs_proto *p, uint32_t *dst, int max_dst)
{
	int n = 0;

	pthread_mutex_lock(&p->lock);
	for (int i = 0; i < MAX_LINKS && n < max_dst; i++) {
		if (p->links[i].state != LINK_FREE && p->links[i].modem == ELRS_MODEM_FLRC && p->links[i].has_seed)
			dst[n++] = p->links[i].flrc_sync_word ? p->links[i].flrc_sync_word : p->links[i].seed;
	}
	pthread_mutex_unlock(&p->lock);
	return n;
}

int elrs_proto_due_weak_hops(struct elrs_proto *p, int64_t now_sample, int tlm_only,
			     struct elrs_tlm_req *out, int max_out)
{
	int n = 0;

	if (!p || !out || max_out <= 0 || now_sample <= 0)
		return 0;
	pthread_mutex_lock(&p->lock);
	for (int i = 0; i < MAX_LINKS && n < max_out; i++) {
		struct elrs_link *l = &p->links[i];

		if (l->state != LINK_LOCKED || l->modem != ELRS_MODEM_LORA)
			continue;
		if (l->last_sample <= 0)
			continue;
		double silent_s = (double)(now_sample - l->last_sample) / p->fs;

		if (silent_s > 3.0)
			continue;
		if (l->last_snr_db >= 8.0f && silent_s < 0.08)
			continue;
		const struct elrs_rate_info *ri = &elrs_rates[l->rate_id];
		double slot_s = (double)ri->interval_us * 1e-6 * p->fs;
		double hop_s = slot_s * (double)ri->hop_interval;
		int sub_hops = (hop_s > 0.030 * p->fs && ri->hop_interval >= 2) ? 2 : 1;
		double win_s = hop_s / (double)sub_hops;
		double margin_s = 1.5e-3 * p->fs;
		double pre_s = 1.0e-3 * p->fs;
		int64_t sub_idx = (int64_t)floor((double)(now_sample - l->base_sample - margin_s) / win_s) - 1;

		if (sub_idx < 0)
			continue;
		int64_t h_idx = sub_idx / sub_hops;
		int64_t h_start = l->base_sample + (int64_t)llround((double)sub_idx * win_s);
		int64_t h_end = h_start + (int64_t)llround(win_s + margin_s);

		if (h_end > now_sample || h_start <= l->last_weak_sched_sample || h_start <= l->last_sample)
			continue;
		/* In mode=tlm with a locked DL grid, keep windows containing a DL slot plus ~4 Hz trickle. */
		if (tlm_only && l->dl_grid_locked && l->obs_tlm_denom >= 2 &&
		    (double)(h_start - l->last_weak_sched_sample) / p->fs < 0.25) {
			int has_tlm_slot = 0;
			int n_slots = ri->hop_interval / sub_hops;

			for (int k = 0; k < n_slots; k++) {
				double sf = (double)(h_start + (int64_t)llround((double)k * slot_s) -
						     l->last_dl_sample) /
					    slot_s;
				int64_t ks = llround(sf);
				int mod = (int)(ks % l->obs_tlm_denom);

				if (mod < 0)
					mod += l->obs_tlm_denom;
				if (fabs(sf - (double)ks) <= 0.35 && mod == 0) {
					has_tlm_slot = 1;
					break;
				}
			}
			if (!has_tlm_slot)
				continue;
		}
		int idx = (int)((l->fhss_phase + h_idx) % ELRS_FHSS_LEN);

		if (idx < 0)
			idx += ELRS_FHSS_LEN;
		l->last_weak_sched_sample = h_start;
		out[n].valid = 1;
		out[n].channel = l->fhss_seq[idx];
		out[n].rate_id = l->rate_id;
		out[n].first_sample = h_start > (int64_t)llround(pre_s) ? h_start - (int64_t)llround(pre_s) : 0;
		out[n].last_sample = h_end;
		n++;
	}
	pthread_mutex_unlock(&p->lock);
	return n;
}

void elrs_proto_set_priority(struct elrs_proto *p, uint32_t uid45, int priority)
{
	uint8_t u4 = (uint8_t)((uid45 >> 8) & 0xFFu);
	uint8_t u5 = (uint8_t)(uid45 & 0xFFu);

	pthread_mutex_lock(&p->lock);
	for (int i = 0; i < MAX_LINKS; i++) {
		if (p->links[i].state != LINK_FREE && p->links[i].uid4 == u4 && p->links[i].uid5 == u5)
			p->links[i].priority = priority;
	}
	pthread_mutex_unlock(&p->lock);
}

void elrs_proto_clear(struct elrs_proto *p)
{
	pthread_mutex_lock(&p->lock);
	memset(p->links, 0, sizeof(p->links));
	memset(p->cands, 0, sizeof(p->cands));
	pthread_mutex_unlock(&p->lock);
}

int elrs_proto_links_json(struct elrs_proto *p, char *dst, size_t cap)
{
	struct elrs_sb sb;
	int first = 1;

	if (cap < 4)
		return 0;
	elrs_sb_init(&sb, dst, cap);
	elrs_sb_puts(&sb, "[");
	pthread_mutex_lock(&p->lock);
	expire_links_locked(p, p->latest_sample);
	for (int i = 0; i < MAX_LINKS; i++) {
		const struct elrs_link *l = &p->links[i];
		char item[512];
		struct elrs_sb isb;

		if (l->state == LINK_FREE)
			continue;
		elrs_sb_init(&isb, item, sizeof(item));
		elrs_sb_printf(&isb,
			       "%s{\"uid\":\"%02x%02x\",\"seed\":\"%08x\",\"version\":%d,\"rate\":\"%s\","
			       "\"modem\":\"%s\",\"ota_proto\":\"%s\",\"state\":\"%s\",\"channel\":%d,\"rssi_dbm\":%.1f,"
			       "\"snr_db\":%.1f,\"tlm_denom\":%d,\"gemini\":%s,\"armed\":%s,\"priority\":%d,"
			       "\"packets\":%llu,\"tlm\":%llu,\"crsf\":%llu,\"mavlink\":%llu",
			       first ? "" : ",", l->uid4, l->uid5, l->has_seed ? l->seed : 0u,
			       l->version, elrs_rates[l->rate_id].name,
			       l->modem == ELRS_MODEM_FLRC ? "flrc" : (l->modem == ELRS_MODEM_GFSK ? "gfsk" : "lora"),
			       l->ota_protocol == 1 ? "mavlink" : "crsf", state_name(l->state),
			       l->last_channel, (double)l->last_rssi_dbm, (double)l->last_snr_db,
			       l->tlm_denom, l->gemini_mode ? "true" : "false",
			       l->armed ? "true" : "false", l->priority,
			       (unsigned long long)l->pkt_count, (unsigned long long)l->tlm_count,
			       (unsigned long long)l->crsf_count, (unsigned long long)l->mavlink_count);
		if (l->has_linkstats) {
			elrs_sb_printf(&isb,
				       ",\"ul_rssi1\":%d,\"ul_rssi2\":%d,\"ul_lq\":%d,\"ul_snr\":%d",
				       l->link_uplink_rssi1, l->link_uplink_rssi2,
				       l->link_uplink_lq, l->link_uplink_snr);
		}
		elrs_sb_puts(&isb, "}");
		if (sb.len + isb.len + 2 >= sb.cap)
			break;
		elrs_sb_puts(&sb, isb.buf);
		first = 0;
	}
	pthread_mutex_unlock(&p->lock);
	elrs_sb_puts(&sb, "]");
	return (int)sb.len;
}

void elrs_proto_counts(struct elrs_proto *p, uint64_t *packets, uint64_t *locked, uint64_t *tlm_frames,
		       uint64_t *crsf_frames, uint64_t *mavlink_frames, int *active_links)
{
	int active = 0;

	pthread_mutex_lock(&p->lock);
	expire_links_locked(p, p->latest_sample);
	for (int i = 0; i < MAX_LINKS; i++)
		if (p->links[i].state != LINK_FREE)
			active++;
	if (packets)
		*packets = p->n_packets;
	if (locked)
		*locked = p->n_locked;
	if (tlm_frames)
		*tlm_frames = p->n_tlm;
	if (crsf_frames)
		*crsf_frames = p->n_crsf;
	if (mavlink_frames)
		*mavlink_frames = p->n_mavlink;
	if (active_links)
		*active_links = active;
	pthread_mutex_unlock(&p->lock);
}
