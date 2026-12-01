// SPDX-License-Identifier: MIT
/* Host-side reader & full-band LO hopper for the WM's hardware MAC monitor (mac_mon.h). */
#define _GNU_SOURCE
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "hw/mt7996/probe_page.h"
#include "mac_mon.h"
#include "wifi.h"

#define MAC_POLL_US		15000u		/* 15 ms poll period (~66 Hz, <0.3% A53 CPU) */
#define MAC_IOCTL_WORDS		64u		/* W1700K_SDR_CTL_MAX */
#define MAC_RING_SIZE		MT7996_PROBE_MACMON_RING_SIZE
#define MAC_STACK_BYTES		(1u << 20)

struct lo_step {
	uint32_t lo_mhz;
	uint32_t pri_mask;
	uint32_t subbands;	/* popcount(pri_mask) */
};

/* Full 5 GHz sweep across 4 160 MHz LO locks:
 *   5250 MHz (0xff): ch 36, 40, 44, 48, 52, 56, 60, 64   (UNII-1 + UNII-2A)
 *   5570 MHz (0xff): ch 100, 104, 108, 112, 116, 120, 124, 128 (UNII-2C)
 *   5650 MHz (0xf0): ch 132, 136, 140, 144               (UNII-2C upper)
 *   5815 MHz (0x1f): ch 149, 153, 157, 161, 165          (UNII-3) */
static const struct lo_step plan_5g[] = {
	{ 5250u, 0xffu, 8u },
	{ 5570u, 0xffu, 8u },
	{ 5650u, 0xf0u, 4u },
	{ 5815u, 0x1fu, 5u },
};

/* Full 6 GHz PSC sweep across 8 160 MHz LO locks (all 15 6 GHz PSC channels, ch 5..229):
 *   6025 (0x22): PSC ch 5 (5975), ch 21 (6055)
 *   6185 (0x22): PSC ch 37 (6135), ch 53 (6215)
 *   6345 (0x22): PSC ch 69 (6295), ch 85 (6375)
 *   6505 (0x22): PSC ch 101 (6455), ch 117 (6535)
 *   6665 (0x22): PSC ch 133 (6615), ch 149 (6695)
 *   6825 (0x22): PSC ch 165 (6775), ch 181 (6855)
 *   6985 (0x22): PSC ch 197 (6935), ch 213 (7015)
 *   7145 (0x02): PSC ch 229 (7095) */
static const struct lo_step plan_6g[] = {
	{ 6025u, 0x22u, 2u },
	{ 6185u, 0x22u, 2u },
	{ 6345u, 0x22u, 2u },
	{ 6505u, 0x22u, 2u },
	{ 6665u, 0x22u, 2u },
	{ 6825u, 0x22u, 2u },
	{ 6985u, 0x22u, 2u },
	{ 7145u, 0x02u, 1u },
};

#define N_PLAN_5G	(sizeof(plan_5g) / sizeof(plan_5g[0]))
#define N_PLAN_6G	(sizeof(plan_6g) / sizeof(plan_6g[0]))

struct mac_mon {
	struct mac_mon_cfg cfg;
	struct radio_io io;
	pthread_mutex_t *rf_lock;
	sniff_emit_fn emit;
	void *emit_ctx;
	mac_mon_fix_fn get_fix;
	void *fix_ctx;

	pthread_t thread;
	atomic_int quit;
	int started;
	uint8_t *block;

	pthread_mutex_t stats_lock;
	struct mac_mon_stats stats;
};

static uint64_t wall_ns_now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_REALTIME, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static uint64_t mono_ms_now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000ull + (uint64_t)t.tv_nsec / 1000000ull;
}

static uint32_t le32_at(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int mac_mon_parse_record(const uint8_t *buf, size_t avail, struct mac_mon_rec *out)
{
	uint32_t w0, w1, w2;
	size_t flen, pad, total;

	if (avail < 4)
		return -1;
	w0 = le32_at(buf);
	if (w0 == MT7996_PROBE_MACMON_WRAP_MAGIC)
		return 0;
	if ((w0 & 0xff000000u) != MT7996_PROBE_MACMON_REC_MAGIC)
		return -1;
	if (avail < MT7996_PROBE_MACMON_REC_HDR_BYTES)
		return -1;
	flen = w0 & 0xffffu;
	if (flen < 14u || flen > MT7996_PROBE_MACMON_MAX_FRAME)
		return -1;
	pad = (flen + 3u) & ~3u;
	total = MT7996_PROBE_MACMON_REC_HDR_BYTES + pad;
	if (total > avail)
		return -1;
	w1 = le32_at(buf + 4);
	w2 = le32_at(buf + 8);
	out->band = (uint8_t)((w0 >> 16) & 0xffu);
	out->frame_len = (uint16_t)flen;
	out->freq_mhz = (uint16_t)(w1 & 0xffffu);
	out->rssi_dbm = (int8_t)((w1 >> 16) & 0xffu);
	out->rate_500k = (uint8_t)((w1 >> 24) & 0xffu);
	out->ts_cycles = w2;
	out->frame = buf + MT7996_PROBE_MACMON_REC_HDR_BYTES;
	return (int)total;
}

static int ctl_write(const struct radio_io *io, const uint32_t *addr, const uint32_t *val, int n)
{
	return io->ctl(io->ctx, addr, val, n, 0, NULL, 0);
}

static int ctl_read_words(const struct radio_io *io, uint32_t addr, uint32_t *out, unsigned int n)
{
	for (unsigned int at = 0; at < n; at += MAC_IOCTL_WORDS) {
		unsigned int k = n - at < MAC_IOCTL_WORDS ? n - at : MAC_IOCTL_WORDS;

		if (io->ctl(io->ctx, NULL, NULL, 0, addr + 4u * at, out + at, (int)k))
			return -1;
	}
	return 0;
}

static void emit_record(struct mac_mon *m, const struct mac_mon_rec *rec, uint64_t t_ns)
{
	uint8_t frame_fcs[MT7996_PROBE_MACMON_MAX_FRAME + 4u];
	uint8_t hdr[CAP_HEADER_MAX];
	struct wifi_ppdu ppdu = { 0 };
	struct gps_fix fix = { 0 };
	const struct gps_fix *fixp = NULL;
	struct cap_meta meta = { 0 };
	uint32_t crc;
	size_t flen = rec->frame_len;
	size_t hlen, blen;

	if (rec->band != 1u && rec->band != 2u)
		return;
	if (flen < 14u || flen > MT7996_PROBE_MACMON_MAX_FRAME)
		return;

	memcpy(frame_fcs, rec->frame, flen);
	crc = wifi_crc32(frame_fcs, flen);
	frame_fcs[flen + 0] = (uint8_t)(crc & 0xffu);
	frame_fcs[flen + 1] = (uint8_t)((crc >> 8) & 0xffu);
	frame_fcs[flen + 2] = (uint8_t)((crc >> 16) & 0xffu);
	frame_fcs[flen + 3] = (uint8_t)((crc >> 24) & 0xffu);

	ppdu.format = WIFI_FMT_OFDM;
	ppdu.rate_500k = rec->rate_500k ? rec->rate_500k : 12u;

	if (m->get_fix && m->get_fix(m->fix_ctx, &fix))
		fixp = &fix;

	meta.p = &ppdu;
	meta.t_ns = t_ns;
	meta.t_mpdu_ns = t_ns;
	meta.freq_hz = (double)rec->freq_mhz * 1e6;
	meta.noise_dbfs = -95.0f;
	meta.sig_dbfs = rec->rssi_dbm > -128 ? (float)rec->rssi_dbm : -95.0f;
	if (rec->rssi_dbm > -128) {
		meta.have_dbm = 1;
		meta.sig_dbm = (float)rec->rssi_dbm;
		meta.noise_dbm = m->cfg.have_noise ? m->cfg.noise_dbm : -95.0f;
	}
	meta.fix = fixp;

	hlen = capture_header(hdr, m->cfg.header, &meta);
	blen = capture_record(m->block, m->cfg.format, t_ns, hdr, hlen, frame_fcs, flen + 4u, 0, fixp);
	if (blen)
		m->emit(m->emit_ctx, m->block, blen);
}

/* Pause a band on the WM, retune its LO via WM RF TUNE (non-blocking SPI slices), and resume. */
static int retune_band(struct mac_mon *m, uint32_t band, const struct lo_step *step)
{
	uint32_t pause_reg = band == 1u ? MT7996_PROBE_MACMON_B1_PAUSE : MT7996_PROBE_MACMON_B2_PAUSE;
	uint32_t lo_reg = band == 1u ? MT7996_PROBE_MACMON_B1_LO_MHZ : MT7996_PROBE_MACMON_B2_LO_MHZ;
	uint32_t mask_reg = band == 1u ? MT7996_PROBE_MACMON_B1_PRI_MASK : MT7996_PROBE_MACMON_B2_PRI_MASK;
	uint32_t a1[1] = { pause_reg }, v1[1] = { 1u };
	uint32_t a3[3] = { lo_reg, mask_reg, pause_reg };
	uint32_t v3[3] = { step->lo_mhz, step->pri_mask, 0u };
	uint64_t hz = (uint64_t)step->lo_mhz * 1000000ull;
	struct radio_err err = { "" };
	int rc;

	if (ctl_write(&m->io, a1, v1, 1))
		return -1;
	if (m->rf_lock)
		pthread_mutex_lock(m->rf_lock);
	rc = radio_rf(&m->io, MT7996_PROBE_CTL_RF_TUNE, band, (uint32_t)hz, (uint32_t)(hz >> 32), NULL, &err);
	if (m->rf_lock)
		pthread_mutex_unlock(m->rf_lock);
	/* Always clear pause even if RF TUNE returned RF_UNLOCKED so band stays active. */
	if (ctl_write(&m->io, a3, v3, 3))
		return -1;
	return rc < 0 ? -1 : 0;
}

static void drain_span(struct mac_mon *m, uint32_t *rd_idx, uint32_t end_idx, uint64_t *n5, uint64_t *n6)
{
	/* Read contiguous ring span [rd_idx, end_idx) in bulk W1700K_SDR_CTL chunks. */
	uint32_t words[MAC_RING_SIZE / 4u];
	uint32_t start = *rd_idx;
	uint32_t bytes = end_idx - start;
	uint32_t nwords = bytes / 4u;
	uint64_t t_ns;

	if (!nwords || start + bytes > MAC_RING_SIZE) {
		*rd_idx = end_idx;
		return;
	}
	if (ctl_read_words(&m->io, MT7996_PROBE_MACMON_RING_BASE + start, words, nwords))
		return;

	t_ns = wall_ns_now();
	const uint8_t *buf = (const uint8_t *)words;
	size_t pos = 0;

	while (pos < bytes) {
		struct mac_mon_rec rec;
		int consumed = mac_mon_parse_record(buf + pos, bytes - pos, &rec);

		if (consumed == 0) {
			/* Wrap sentinel: caller will resume from 0. */
			*rd_idx = 0u;
			return;
		}
		if (consumed < 0) {
			/* Resync to end_idx on corrupt header. */
			*rd_idx = end_idx;
			return;
		}
		emit_record(m, &rec, t_ns);
		if (rec.band == 1u)
			(*n5)++;
		else if (rec.band == 2u)
			(*n6)++;
		pos += (size_t)consumed;
	}
	*rd_idx = end_idx >= MAC_RING_SIZE ? 0u : end_idx;
}

static void *mac_mon_thread(void *arg)
{
	struct mac_mon *m = arg;
	uint32_t en = (m->cfg.enable_5g ? MT7996_PROBE_MACMON_EN_B1 : 0u) |
		      (m->cfg.enable_6g ? MT7996_PROBE_MACMON_EN_B2 : 0u);
	uint32_t dwell_ms = m->cfg.dwell_ms >= 20 && m->cfg.dwell_ms <= 2000 ? (uint32_t)m->cfg.dwell_ms : 110u;
	size_t idx_5g = 0, idx_6g = N_PLAN_6G - 1u;
	uint32_t rd_idx = 0;
	uint64_t now_ms, next_5g_ms, next_6g_ms;
	uint64_t local_5g = 0, local_6g = 0, retunes_5g = 0, retunes_6g = 0;

	setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -5);
	/* Start cleanly: reset ENABLE=0, configure initial LOs (Band 1 @ 5250, Band 2 @ 6105), then enable. */
	{
		uint32_t off_a = MT7996_PROBE_MACMON_ENABLE, off_v = 0u;
		ctl_write(&m->io, &off_a, &off_v, 1);
		usleep(20000);
	}
	{
		/* Band 1 starts at radio_bring_up's 5250 MHz (plan_5g[0]); Band 2 starts at 6105 MHz
		 * (covers PSC ch 21 & 37 at pri=1,5 -> mask 0x22) and steps through plan_6g[]. */
		uint32_t init_a[8] = {
			MT7996_PROBE_MACMON_DWELL_MS,
			MT7996_PROBE_MACMON_B1_LO_MHZ,
			MT7996_PROBE_MACMON_B2_LO_MHZ,
			MT7996_PROBE_MACMON_B1_PRI_MASK,
			MT7996_PROBE_MACMON_B2_PRI_MASK,
			MT7996_PROBE_MACMON_B1_PAUSE,
			MT7996_PROBE_MACMON_B2_PAUSE,
			MT7996_PROBE_MACMON_ENABLE,
		};
		uint32_t init_v[8] = {
			dwell_ms,
			plan_5g[0].lo_mhz,
			6105u,
			plan_5g[0].pri_mask,
			0x22u,
			0u,
			0u,
			en,
		};
		if (ctl_write(&m->io, init_a, init_v, 8))
			return NULL;
	}

	now_ms = mono_ms_now();
	next_5g_ms = now_ms + plan_5g[0].subbands * dwell_ms + 40u;
	next_6g_ms = now_ms + 2u * dwell_ms + 40u;

	while (!atomic_load(&m->quit)) {
		uint32_t hdr[MT7996_PROBE_MACMON_HDR_WORDS];

		if (!ctl_read_words(&m->io, MT7996_PROBE_MACMON_BASE, hdr, MT7996_PROBE_MACMON_HDR_WORDS)) {
			uint32_t wr_idx = hdr[3];

			if (hdr[2] == 0u && wr_idx == 0u && rd_idx != 0u)
				rd_idx = 0u;
			if (wr_idx < MAC_RING_SIZE && !(wr_idx & 3u) && rd_idx != wr_idx) {
				if (wr_idx > rd_idx) {
					drain_span(m, &rd_idx, wr_idx, &local_5g, &local_6g);
				} else {
					/* Producer wrapped: drain tail [rd_idx, RING_SIZE), then [0, wr_idx). */
					drain_span(m, &rd_idx, MAC_RING_SIZE, &local_5g, &local_6g);
					if (rd_idx == 0u && wr_idx > 0u)
						drain_span(m, &rd_idx, wr_idx, &local_5g, &local_6g);
				}
				uint32_t rd_a = MT7996_PROBE_MACMON_RD_IDX;
				ctl_write(&m->io, &rd_a, &rd_idx, 1);
			}

			pthread_mutex_lock(&m->stats_lock);
			m->stats.frames_5g = local_5g;
			m->stats.frames_6g = local_6g;
			m->stats.ring_drops = hdr[13];
			m->stats.data_drops = hdr[14];
			m->stats.pse_free = hdr[15];
			m->stats.hops_5g = hdr[16];
			m->stats.hops_6g = hdr[17];
			m->stats.band1_mhz = hdr[9];
			m->stats.band2_mhz = hdr[10];
			m->stats.retunes_5g = retunes_5g;
			m->stats.retunes_6g = retunes_6g;
			m->stats.running = hdr[4] != 0u;
			pthread_mutex_unlock(&m->stats_lock);
		}

		/* Full-band LO stepping across 5 GHz (UNII-1/2A/2C/3) and 6 GHz (all 15 PSCs). */
		now_ms = mono_ms_now();
		if (m->cfg.enable_5g && !atomic_load(&m->quit) && now_ms >= next_5g_ms) {
			idx_5g = (idx_5g + 1u) % N_PLAN_5G;
			if (!retune_band(m, 1u, &plan_5g[idx_5g]))
				retunes_5g++;
			next_5g_ms = mono_ms_now() + plan_5g[idx_5g].subbands * dwell_ms + 40u;
		}
		now_ms = mono_ms_now();
		if (m->cfg.enable_6g && !atomic_load(&m->quit) && now_ms >= next_6g_ms) {
			idx_6g = (idx_6g + 1u) % N_PLAN_6G;
			if (!retune_band(m, 2u, &plan_6g[idx_6g]))
				retunes_6g++;
			next_6g_ms = mono_ms_now() + plan_6g[idx_6g].subbands * dwell_ms + 40u;
		}

		usleep(MAC_POLL_US);
	}

	/* Disable WM hardware MAC monitor cleanly so PSE returns to 1024 free pages. */
	{
		uint32_t off_a = MT7996_PROBE_MACMON_ENABLE, off_v = 0u;
		ctl_write(&m->io, &off_a, &off_v, 1);
	}
	pthread_mutex_lock(&m->stats_lock);
	m->stats.running = 0;
	pthread_mutex_unlock(&m->stats_lock);
	return NULL;
}

struct mac_mon *mac_mon_start(const struct mac_mon_cfg *cfg, const struct radio_io *io,
			      pthread_mutex_t *rf_lock, sniff_emit_fn emit, void *emit_ctx,
			      mac_mon_fix_fn get_fix, void *fix_ctx)
{
	pthread_attr_t attr;
	struct mac_mon *m;
	int rc;

	if (!cfg || (!cfg->enable_5g && !cfg->enable_6g) || !io || !emit)
		return NULL;
	m = calloc(1, sizeof(*m));
	if (!m)
		return NULL;
	m->block = malloc(CAP_BLOCK_MAX);
	if (!m->block) {
		free(m);
		return NULL;
	}
	m->cfg = *cfg;
	m->io = *io;
	m->rf_lock = rf_lock;
	m->emit = emit;
	m->emit_ctx = emit_ctx;
	m->get_fix = get_fix;
	m->fix_ctx = fix_ctx;
	pthread_mutex_init(&m->stats_lock, NULL);
	atomic_store(&m->quit, 0);
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, MAC_STACK_BYTES);
	rc = pthread_create(&m->thread, &attr, mac_mon_thread, m);
	pthread_attr_destroy(&attr);
	if (rc) {
		pthread_mutex_destroy(&m->stats_lock);
		free(m->block);
		free(m);
		return NULL;
	}
	m->started = 1;
	return m;
}

void mac_mon_stop(struct mac_mon *m)
{
	if (!m)
		return;
	atomic_store(&m->quit, 1);
	if (m->started)
		pthread_join(m->thread, NULL);
	pthread_mutex_destroy(&m->stats_lock);
	free(m->block);
	free(m);
}

void mac_mon_stats(struct mac_mon *m, struct mac_mon_stats *out)
{
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	if (!m)
		return;
	pthread_mutex_lock(&m->stats_lock);
	*out = m->stats;
	pthread_mutex_unlock(&m->stats_lock);
}
