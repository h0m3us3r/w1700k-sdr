// SPDX-License-Identifier: MIT
/* Thread-safe per-device tracker and overflow-safe JSON serializers (esb.h).
 *
 * Groups validated packets by (address, rate, protocol kind), tracks the 126-channel
 * hop mask and per-channel hit counts, applies two-hit confirmation (2 hits for ESB
 * CRC-16, 3 hits for CRC-8 / legacy / XN297) to eliminate false-positive noise devices,
 * and omits payloads unless explicitly enabled (privacy by default).
 */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "esb.h"

struct esb_device {
	int used;
	uint8_t addr[ESB_ADDR_MAX];
	int addr_len;
	int rate_bps;
	enum esb_kind kind;
	int crc_len;
	uint8_t chan_mask[16];
	uint32_t chan_hits[ESB_NCHAN];
	uint64_t hits;
	int confirmed;
	uint64_t first_ns, last_ns;
	float rssi_dbfs, noise_dbfs;
	float rssi_dbm, noise_dbm;
	int have_dbm;
	float cfo_hz;
	int has_fix;
	struct gps_fix fix;
	int last_pid, last_no_ack;
	int last_payload_len;
	uint8_t last_payload[ESB_PAYLOAD_MAX];
	uint16_t plen_hits[ESB_PAYLOAD_MAX + 1];
};

#define TRACK_HTAB_SIZE 2048
#define TRACK_HTAB_MASK (TRACK_HTAB_SIZE - 1u)

struct esb_tracker {
	struct esb_track_cfg cfg;
	pthread_mutex_t lock;
	struct esb_device devs[ESB_TRACK_MAX];
	int16_t htab[TRACK_HTAB_SIZE];		/* O(1) L1-resident hash index into devs[], -1 empty */
	int16_t conf_list[ESB_TRACK_MAX];	/* compact list of confirmed device indices */
	int n_conf;
};

static inline uint32_t track_hash(const uint8_t *addr, int addr_len, int rate_bps, enum esb_kind kind)
{
	uint32_t h = 2166136261u ^ (uint32_t)addr_len ^ ((uint32_t)kind << 4) ^ ((uint32_t)rate_bps >> 12);

	for (int i = 0; i < addr_len; i++) {
		h ^= addr[i];
		h *= 16777619u;
	}
	return h ^ (h >> 16);
}

static void track_rebuild_index_locked(struct esb_tracker *t)
{
	for (int i = 0; i < TRACK_HTAB_SIZE; i++)
		t->htab[i] = -1;
	t->n_conf = 0;
	for (int i = 0; i < ESB_TRACK_MAX; i++) {
		const struct esb_device *e = &t->devs[i];

		if (!e->used)
			continue;
		uint32_t slot = track_hash(e->addr, e->addr_len, e->rate_bps, e->kind) & TRACK_HTAB_MASK;

		while (t->htab[slot] >= 0)
			slot = (slot + 1u) & TRACK_HTAB_MASK;
		t->htab[slot] = (int16_t)i;
		if (e->confirmed)
			t->conf_list[t->n_conf++] = (int16_t)i;
	}
}

static struct esb_device *track_find_locked(struct esb_tracker *t, const uint8_t *addr,
					    int addr_len, int rate_bps, enum esb_kind kind)
{
	uint32_t slot = track_hash(addr, addr_len, rate_bps, kind) & TRACK_HTAB_MASK;

	for (;;) {
		int16_t idx = t->htab[slot];

		if (idx < 0)
			return NULL;
		struct esb_device *e = &t->devs[idx];

		if (e->used && e->addr_len == addr_len && e->rate_bps == rate_bps && e->kind == kind &&
		    memcmp(e->addr, addr, (size_t)addr_len) == 0)
			return e;
		slot = (slot + 1u) & TRACK_HTAB_MASK;
	}
}

static const char *kind_name(enum esb_kind k)
{
	switch (k) {
	case ESB_ENHANCED:
		return "esb";
	case ESB_LEGACY:
		return "legacy";
	case ESB_XN297:
		return "xn297";
	case ESB_XN297_ENHANCED:
		return "xn297_esb";
	case ESB_EXT9:
		return "esb9";
	}
	return "esb";
}

static int popcount64(uint64_t x)
{
	int c = 0;

	while (x) {
		x &= x - 1ull;
		c++;
	}
	return c;
}

/* Detect 1..7 bit preamble-shifted shadows of an active confirmed device's [preamble || addr]
 * (both right-shifted into preamble s=1..7 like ab4ad4d4e6, ab4a54d4e6, 55a56a6a73, 55a56a,
 * aad2b5, aab4ad AND left-shifted s=9..15 like ad2b53539d from 0x55 || 5695a9a9cc..cf).
 * Explicitly skips s == 8 (shift == 0) so byte-aligned sibling pipes (cc/cd/ce/cf) are never matched. */
static int is_shifted_shadow_locked(const struct esb_tracker *t, const struct esb_device *cand)
{
	uint64_t cval = 0;
	int cbits = cand->addr_len * 8;

	for (int k = 0; k < cand->addr_len; k++)
		cval = (cval << 8) | cand->addr[k];

	for (int ci = 0; ci < t->n_conf; ci++) {
		const struct esb_device *e = &t->devs[t->conf_list[ci]];

		if (!e->used || !e->confirmed || e == cand)
			continue;
		if (e->hits < 10 || e->rate_bps != cand->rate_bps || e->addr_len < 4)
			continue;
		if (cand->hits * 10 >= e->hits)
			continue;
		uint64_t pre = (e->addr[0] & 0x80u) ? 0xAAull : 0x55ull;
		uint64_t base = pre;
		int bbits = 8 + e->addr_len * 8;

		for (int k = 0; k < e->addr_len; k++)
			base = (base << 8) | e->addr[k];
		for (int s = 1; s <= 19; s++) {
			if (s == 8 || s == 16)
				continue;	/* byte-aligned shift == 0: never suppress sibling pipes! */
			int ov = bbits - s;

			if (ov > cbits)
				ov = cbits;
			if (ov < 24)
				break;
			uint64_t mask = (ov == 64) ? ~0ull : ((1ull << ov) - 1ull);
			uint64_t sb = (base >> (bbits - s - ov)) & mask;
			uint64_t sc = (cval >> (cbits - ov)) & mask;
			int max_err = ov >= 32 ? 2 : 1;

			if (popcount64(sb ^ sc) <= max_err)
				return 1;
		}
	}
	return 0;
}

void esb_track_cfg_default(struct esb_track_cfg *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->confirm_crc16 = 2;
	cfg->confirm_other = 3;
	cfg->expire_ms = 300000.0;
	cfg->keep_payload = 1;
}

struct esb_tracker *esb_track_new(const struct esb_track_cfg *cfg)
{
	struct esb_tracker *t = calloc(1, sizeof(*t));

	if (!t)
		return NULL;
	if (cfg)
		t->cfg = *cfg;
	else
		esb_track_cfg_default(&t->cfg);
	if (t->cfg.confirm_crc16 < 1)
		t->cfg.confirm_crc16 = 1;
	if (t->cfg.confirm_other < 1)
		t->cfg.confirm_other = 1;
	pthread_mutex_init(&t->lock, NULL);
	track_rebuild_index_locked(t);
	return t;
}

void esb_track_free(struct esb_tracker *t)
{
	if (!t)
		return;
	pthread_mutex_destroy(&t->lock);
	free(t);
}

void esb_track_set_keep_payload(struct esb_tracker *t, int keep)
{
	if (!t)
		return;
	pthread_mutex_lock(&t->lock);
	t->cfg.keep_payload = keep ? 1 : 0;
	if (!t->cfg.keep_payload) {
		for (int i = 0; i < ESB_TRACK_MAX; i++) {
			t->devs[i].last_payload_len = 0;
			memset(t->devs[i].last_payload, 0, sizeof(t->devs[i].last_payload));
		}
	}
	pthread_mutex_unlock(&t->lock);
}

void esb_track_clear(struct esb_tracker *t)
{
	if (!t)
		return;
	pthread_mutex_lock(&t->lock);
	memset(t->devs, 0, sizeof(t->devs));
	track_rebuild_index_locked(t);
	pthread_mutex_unlock(&t->lock);
}

static void expire_locked(struct esb_tracker *t, uint64_t now_ns)
{
	if (t->cfg.expire_ms <= 0.0 || !now_ns)
		return;
	uint64_t ttl_ns = (uint64_t)(t->cfg.expire_ms * 1e6);
	int removed = 0;

	for (int i = 0; i < ESB_TRACK_MAX; i++) {
		if (t->devs[i].used && now_ns > t->devs[i].last_ns && now_ns - t->devs[i].last_ns > ttl_ns) {
			memset(&t->devs[i], 0, sizeof(t->devs[i]));
			removed = 1;
		}
	}
	if (removed)
		track_rebuild_index_locked(t);
}

int esb_track_add(struct esb_tracker *t, const struct esb_packet *p, const struct esb_rx_meta *m)
{
	if (!t || !p || !m)
		return 0;

	pthread_mutex_lock(&t->lock);
	struct esb_device *d = track_find_locked(t, p->addr, p->addr_len, m->rate_bps, p->kind);
	int is_new = 0;

	if (!d) {
		int free_idx = -1;

		for (int i = 0; i < ESB_TRACK_MAX; i++) {
			if (!t->devs[i].used) {
				free_idx = i;
				break;
			}
		}
		if (free_idx < 0) {
			expire_locked(t, m->t_ns);
			for (int i = 0; i < ESB_TRACK_MAX; i++) {
				if (!t->devs[i].used) {
					free_idx = i;
					break;
				}
			}
		}
		int evicted = 0;

		if (free_idx < 0) {
			/* Evict the oldest unconfirmed device first, otherwise oldest overall. */
			int best_unconf = -1, best_any = 0;

			for (int i = 0; i < ESB_TRACK_MAX; i++) {
				if (!t->devs[i].confirmed &&
				    (best_unconf < 0 || t->devs[i].last_ns < t->devs[best_unconf].last_ns))
					best_unconf = i;
				if (t->devs[i].last_ns < t->devs[best_any].last_ns)
					best_any = i;
			}
			free_idx = best_unconf >= 0 ? best_unconf : best_any;
			evicted = 1;
		}
		d = &t->devs[free_idx];
		memset(d, 0, sizeof(*d));
		d->used = 1;
		d->addr_len = p->addr_len;
		memcpy(d->addr, p->addr, (size_t)p->addr_len);
		d->rate_bps = m->rate_bps;
		d->kind = p->kind;
		d->crc_len = p->crc_len;
		d->first_ns = m->t_ns;
		is_new = 1;
		if (evicted) {
			track_rebuild_index_locked(t);
		} else {
			uint32_t slot = track_hash(d->addr, d->addr_len, d->rate_bps, d->kind) & TRACK_HTAB_MASK;

			while (t->htab[slot] >= 0)
				slot = (slot + 1u) & TRACK_HTAB_MASK;
			t->htab[slot] = (int16_t)free_idx;
		}
	}

	d->hits++;
	if (m->t_ns < d->first_ns)
		d->first_ns = m->t_ns;
	d->crc_len = p->crc_len;
	if (m->channel >= 0 && m->channel < ESB_NCHAN) {
		d->chan_mask[m->channel >> 3] |= (uint8_t)(1u << (m->channel & 7));
		d->chan_hits[m->channel]++;
	}
	if (d->hits == 1 || m->t_ns >= d->last_ns) {
		d->last_ns = m->t_ns;
		d->rssi_dbfs = m->rssi_dbfs;
		d->noise_dbfs = m->noise_dbfs;
		d->rssi_dbm = m->rssi_dbm;
		d->noise_dbm = m->noise_dbm;
		d->have_dbm = m->have_dbm;
		d->cfo_hz = m->cfo_hz;
		if (m->has_fix) {
			d->has_fix = 1;
			d->fix = m->fix;
		}
		d->last_pid = p->pid;
		d->last_no_ack = p->no_ack;
		if (t->cfg.keep_payload && p->payload_len > 0 && p->payload_len <= ESB_PAYLOAD_MAX) {
			d->last_payload_len = p->payload_len;
			memcpy(d->last_payload, p->payload, (size_t)p->payload_len);
		} else {
			d->last_payload_len = 0;
		}
	} else if (m->has_fix && !d->has_fix) {
		d->has_fix = 1;
		d->fix = m->fix;
	}

	if (p->payload_len >= 0 && p->payload_len <= ESB_PAYLOAD_MAX &&
	    d->plen_hits[p->payload_len] < UINT16_MAX)
		d->plen_hits[p->payload_len]++;

	int need = ((p->kind == ESB_ENHANCED || p->kind == ESB_EXT9) && p->crc_len == 2 && p->addr_len >= 4)
			   ? t->cfg.confirm_crc16
			   : t->cfg.confirm_other;
	int eff_hits = (p->kind == ESB_LEGACY && p->payload_len >= 0 && p->payload_len <= ESB_PAYLOAD_MAX)
			       ? (int)d->plen_hits[p->payload_len]
			       : (int)d->hits;
	int ret;

	if (d->confirmed) {
		ret = 2;
	} else if (is_shifted_shadow_locked(t, d)) {
		/* Preamble-shifted ghost of an active confirmed device on this channel: drop
		 * from both device table and PCAP/SSE output (return -1). */
		memset(d, 0, sizeof(*d));
		track_rebuild_index_locked(t);
		ret = -1;
	} else if (eff_hits >= need) {
		d->confirmed = 1;
		t->conf_list[t->n_conf++] = (int16_t)(d - t->devs);
		ret = 1;
	} else {
		ret = 0;
	}
	(void)is_new;
	pthread_mutex_unlock(&t->lock);
	return ret;
}

int esb_track_prefers_legacy(struct esb_tracker *t, const uint8_t *addr, int addr_len, int rate_bps)
{
	int has_leg = 0, has_ext9 = 0;

	if (!t || !addr || addr_len <= 0)
		return 0;
	pthread_mutex_lock(&t->lock);
	for (int i = 0; i < ESB_TRACK_MAX; i++) {
		const struct esb_device *e = &t->devs[i];

		if (!e->used || e->addr_len != addr_len || e->rate_bps != rate_bps)
			continue;
		if (memcmp(e->addr, addr, (size_t)addr_len) != 0)
			continue;
		if (e->kind == ESB_LEGACY && e->plen_hits[ESB_PAYLOAD_MAX] > 0)
			has_leg = 1;
		else if (e->kind == ESB_EXT9 && e->hits > 0)
			has_ext9 = 1;
	}
	pthread_mutex_unlock(&t->lock);
	return has_leg && !has_ext9;
}

void esb_track_expire(struct esb_tracker *t, uint64_t now_ns)
{
	if (!t)
		return;
	pthread_mutex_lock(&t->lock);
	expire_locked(t, now_ns);
	pthread_mutex_unlock(&t->lock);
}

void esb_track_counts(struct esb_tracker *t, int *total_devs, int *confirmed_devs)
{
	int tot = 0, conf = 0;

	if (t) {
		pthread_mutex_lock(&t->lock);
		for (int i = 0; i < ESB_TRACK_MAX; i++) {
			if (!t->devs[i].used)
				continue;
			tot++;
			if (t->devs[i].confirmed)
				conf++;
		}
		pthread_mutex_unlock(&t->lock);
	}
	if (total_devs)
		*total_devs = tot;
	if (confirmed_devs)
		*confirmed_devs = conf;
}

static void sb_put_hex(struct esb_sb *sb, const uint8_t *bytes, int len)
{
	static const char hex[] = "0123456789abcdef";

	esb_sb_puts(sb, "\"");
	for (int i = 0; i < len; i++) {
		char pair[3] = { hex[bytes[i] >> 4], hex[bytes[i] & 0x0f], '\0' };
		esb_sb_puts(sb, pair);
	}
	esb_sb_puts(sb, "\"");
}

int esb_track_json(struct esb_tracker *t, char *buf, size_t cap, uint64_t now_ns)
{
	struct esb_sb sb;

	esb_sb_init(&sb, buf, cap);
	esb_sb_puts(&sb, "[");
	if (!t) {
		esb_sb_puts(&sb, "]");
		return (int)sb.len;
	}
	pthread_mutex_lock(&t->lock);
	if (now_ns)
		expire_locked(t, now_ns);
	int keep_payload = t->cfg.keep_payload;
	int first = 1;

	for (int i = 0; i < ESB_TRACK_MAX; i++) {
		const struct esb_device *d = &t->devs[i];
		char item[1536];
		struct esb_sb isb;

		if (!d->used || !d->confirmed)
			continue;
		esb_sb_init(&isb, item, sizeof(item));
		if (!first)
			esb_sb_puts(&isb, ",");

		esb_sb_puts(&isb, "{\"addr\":");
		sb_put_hex(&isb, d->addr, d->addr_len);
		esb_sb_printf(&isb,
			      ",\"addr_len\":%d,\"kind\":\"%s\",\"rate_bps\":%d,\"crc_len\":%d,"
			      "\"hits\":%llu,\"first_ns\":%llu,\"last_ns\":%llu,"
			      "\"rssi_dbfs\":%.1f,\"noise_dbfs\":%.1f,\"cfo_hz\":%.0f,"
			      "\"last_pid\":%d,\"last_no_ack\":%d,\"last_payload_len\":%d",
			      d->addr_len, kind_name(d->kind), d->rate_bps, d->crc_len,
			      (unsigned long long)d->hits, (unsigned long long)d->first_ns,
			      (unsigned long long)d->last_ns, (double)d->rssi_dbfs,
			      (double)d->noise_dbfs, (double)d->cfo_hz,
			      d->last_pid, d->last_no_ack, d->last_payload_len);
		if (d->have_dbm)
			esb_sb_printf(&isb, ",\"rssi_dbm\":%.1f,\"noise_dbm\":%.1f",
				      (double)d->rssi_dbm, (double)d->noise_dbm);
		if (d->has_fix)
			esb_sb_printf(&isb, ",\"rx_gps\":{\"lat\":%.7f,\"lon\":%.7f,\"alt_m\":%.1f}",
				      d->fix.lat, d->fix.lon, d->fix.alt_m);
		if (keep_payload && d->last_payload_len > 0) {
			esb_sb_puts(&isb, ",\"last_payload\":");
			sb_put_hex(&isb, d->last_payload, d->last_payload_len);
		}
		esb_sb_puts(&isb, ",\"channels\":[");
		int cfirst = 1;

		for (int c = 0; c < ESB_NCHAN; c++) {
			if (d->chan_mask[c >> 3] & (1u << (c & 7))) {
				if (!cfirst)
					esb_sb_puts(&isb, ",");
				cfirst = 0;
				esb_sb_printf(&isb, "%d", c);
			}
		}
		esb_sb_puts(&isb, "]}");
		if (isb.truncated || sb.len + isb.len + 2 >= sb.cap)
			break;
		esb_sb_puts(&sb, isb.buf);
		first = 0;
	}
	pthread_mutex_unlock(&t->lock);
	esb_sb_puts(&sb, "]");
	return (int)sb.len;
}

int esb_packet_json(const struct esb_packet *p, const struct esb_rx_meta *m, int confirmed,
		    int include_payload, char *buf, size_t cap)
{
	struct esb_sb sb;

	esb_sb_init(&sb, buf, cap);
	esb_sb_puts(&sb, "{\"type\":\"packet\",\"addr\":");
	sb_put_hex(&sb, p->addr, p->addr_len);
	esb_sb_printf(&sb,
		      ",\"addr_len\":%d,\"kind\":\"%s\",\"channel\":%d,\"freq_mhz\":%d,"
		      "\"rate_bps\":%d,\"pid\":%d,\"no_ack\":%d,\"payload_len\":%d,"
		      "\"crc_len\":%d,\"crc\":\"0x%0*x\",\"confirmed\":%s,\"t_ns\":%llu,"
		      "\"rssi_dbfs\":%.1f,\"noise_dbfs\":%.1f,\"cfo_hz\":%.0f",
		      p->addr_len, kind_name(p->kind), m->channel, 2400 + m->channel,
		      m->rate_bps, p->pid, p->no_ack, p->payload_len, p->crc_len,
		      p->crc_len * 2, (unsigned)p->crc, confirmed ? "true" : "false",
		      (unsigned long long)m->t_ns, (double)m->rssi_dbfs,
		      (double)m->noise_dbfs, (double)m->cfo_hz);
	if (m->have_dbm)
		esb_sb_printf(&sb, ",\"rssi_dbm\":%.1f,\"noise_dbm\":%.1f",
			      (double)m->rssi_dbm, (double)m->noise_dbm);
	if (m->has_fix)
		esb_sb_printf(&sb, ",\"rx_gps\":{\"lat\":%.7f,\"lon\":%.7f,\"alt_m\":%.1f}",
			      m->fix.lat, m->fix.lon, m->fix.alt_m);
	if (include_payload && p->payload_len > 0) {
		esb_sb_puts(&sb, ",\"payload\":");
		sb_put_hex(&sb, p->payload, p->payload_len);
	}
	esb_sb_puts(&sb, "}");
	return (int)sb.len;
}
