/* SPDX-License-Identifier: MIT */
/* Host-side reader & full-band LO hopper for the WM's hardware MAC monitor (firmware/stream/mac_mon.h).
 *
 * Runs on a lightweight background thread while Band 0 ICAP0 wideband capture streams continuously:
 *   - Polls the WM's lock-free SRAM ring at MT7996_PROBE_MACMON_BASE via W1700K_SDR_CTL.
 *   - Re-appends the IEEE 802.11 4-byte CRC-32 FCS (hardware RMAC already verified and stripped it),
 *     wraps each 5 GHz / 6 GHz management frame in a PPI or radiotap header + pcapng/pcap record
 *     (with GPS geolocation when available), and emits it onto the same capture sink as Band 0.
 *   - Periodically steps Band 1 (5 GHz) and Band 2 (6 GHz) LOs via WM RF TUNE across all 5 GHz
 *     channels (UNII-1/2A/2C/3: ch 36..165) and all 6 GHz PSC channels (ch 5..229), while the WM
 *     handles 2.05 us primary-20 subband hopping within each 160 MHz LO lock.
 */
#ifndef SNIFFER_MAC_MON_H
#define SNIFFER_MAC_MON_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "capture.h"
#include "gps.h"
#include "radio.h"
#include "sniff.h"

struct mac_mon_cfg {
	int enable_5g;			/* 1: enable Band 1 (5 GHz) HW MAC monitor */
	int enable_6g;			/* 1: enable Band 2 (6 GHz) HW MAC monitor */
	int dwell_ms;			/* primary-20 subband dwell (ms), default 110 */
	int format;			/* CAP_PCAPNG or CAP_PCAP */
	int header;			/* CAP_HEADER_PPI or CAP_HEADER_RADIOTAP */
	int have_noise;
	float noise_dbm;
};

struct mac_mon_stats {
	uint64_t frames_5g, frames_6g;
	uint64_t ring_drops, data_drops;
	uint64_t hops_5g, hops_6g;
	uint64_t retunes_5g, retunes_6g;
	uint32_t band1_mhz, band2_mhz;
	uint32_t pse_free;
	int running;
};

/* One decoded record from the WM's SRAM ring (exposed for unit tests). */
struct mac_mon_rec {
	uint8_t band;			/* 1 = 5 GHz, 2 = 6 GHz */
	uint16_t freq_mhz;
	int8_t rssi_dbm;		/* -128 if unknown */
	uint8_t rate_500k;
	uint32_t ts_cycles;
	uint16_t frame_len;
	const uint8_t *frame;		/* points into caller buffer */
};

/* Parse one record from a linear ring slice `buf[0..avail)`.
 * Returns:
 *   > 0 : bytes consumed for a valid record (populated in *out),
 *     0 : wrap sentinel encountered (caller should wrap rd_idx to 0),
 *    -1 : malformed / incomplete (caller should resync). */
int mac_mon_parse_record(const uint8_t *buf, size_t avail, struct mac_mon_rec *out);

typedef int (*mac_mon_fix_fn)(void *ctx, struct gps_fix *out);

struct mac_mon;

struct mac_mon *mac_mon_start(const struct mac_mon_cfg *cfg, const struct radio_io *io,
			      pthread_mutex_t *rf_lock, sniff_emit_fn emit, void *emit_ctx,
			      mac_mon_fix_fn get_fix, void *fix_ctx);
void mac_mon_stop(struct mac_mon *m);
void mac_mon_stats(struct mac_mon *m, struct mac_mon_stats *out);

#endif
