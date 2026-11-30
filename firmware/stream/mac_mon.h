/* SPDX-License-Identifier: MIT */
/* Receive-only hardware MAC monitor for bands 1 (5 GHz) and 2 (6 GHz), running alongside Band 0
 * wideband ICAP0 capture inside the stream producer's idle budget.
 *
 * Hardware path (verified live on MT7996 alongside Band 0 ICAP0):
 *   - UMAC_BAND_EN (0x820ce808) bits 25/26 enable bands 1/2 toward PSE/MDP.
 *   - LMAC_BN2_MISC (0x830d0000) |= 0xe0 enables band-2 LMAC clocks/reset.
 *   - MDP_DCR0 (0x820cc800) RX_HDR_TRANS_EN cleared for raw 802.11 frames; per-band MDP control
 *     words (0x820cc988 / 0x820cca68) stay at defaults so MDP routes Band 1 mgmt -> HIF Q2,
 *     Band 1 data -> HIF Q6, Band 2 mgmt -> HIF Q3, Band 2 data -> HIF Q12, Action -> CPU Q0.
 *   - ARB_SCR(b): TX_DIS always forced 1, RX_DIS cleared (receive-only).
 *   - RMAC_RFCR/RFCR1(b): drop FCS failures and all control frames in hardware.
 *   - DMA_DCR0(b): DMA_DCR0_RXD_G3_EN (BIT 22) enables Group 3 P-RXV (4-chain RCPI -> RSSI dBm).
 *   - ARB_RQCR(b): RX_START (BIT 0) starts hardware MAC RX.
 *   - Every dequeued PSE FID is ALWAYS released to RLS Q (pid=3, qid=0x7f, op=1) immediately so
 *     PSE never leaks pages.
 *   - Primary-20 subband hopping (2.05 us, zero PLL retune) writes PHY_BN_MODE[23:20],
 *     TMAC_TFCR0[19:16] and RMAC_CHFREQ[7:0].
 */
#ifndef STREAM_MAC_MON_H
#define STREAM_MAC_MON_H

#include "hw/mt7996/mac.h"
#include "hw/mt7996/mcu_map.h"
#include "hw/mt7996/phy.h"
#include "hw/mt7996/phy_cal.h"
#include "hw/mt7996/probe_page.h"

struct mac_mon {
	uint32_t active;		/* bit0=band1, bit1=band2 currently enabled in HW */
	uint32_t wr_idx;		/* mirror of MT7996_PROBE_MACMON_WR_IDX */
	uint32_t b1_pri, b2_pri;	/* current primary-20 subband index (0..7) */
	uint32_t b1_freq, b2_freq;	/* current primary-20 centre frequency (MHz) */
	uint32_t b1_paused, b2_paused;
	uint32_t hop_at;		/* rdcycle() of last subband hop */
	uint32_t poll_cnt;
};

#define MACMON_PSE_SPIN		512u
#define MACMON_DEFAULT_DWELL_MS	40u

/* Default legacy OFDM 500 kbps rate table for Connac3 P-RXV TX_RATE[3:0] (6..54 Mbps). */
static inline uint8_t mac_mon_ofdm_rate(uint32_t v0, uint32_t v2)
{
	static const uint8_t ofdm[8] = { 96, 48, 24, 12, 108, 72, 36, 18 };
	uint32_t mode = (v2 >> 11) & 0xfu;
	uint32_t idx = v0 & 0x7fu;

	if (mode == 1u)		/* LEGACY_OFDM */
		return ofdm[idx & 7u];
	return 12u;		/* 6 Mbps fallback for HT/VHT/HE/EHT mgmt */
}

static __attribute__((noinline)) void mac_mon_pse_release(uint32_t fid)
{
	for (uint32_t t = MACMON_PSE_SPIN; t && (R32(MT7996_PSE_C_EN_QUEUE) & PSE_C_BUSY); t--)
		;
	asm volatile("fence ir, ow" ::: "memory");
	R32(MT7996_PSE_C_EN_QUEUE_FID) = (fid & PSE_C_FID_MASK) | (PSE_C_FID_MASK << 16);
	R32(MT7996_PSE_C_EN_QUEUE) = PSE_C_BUSY | HW_PREP(PSE_C_QID, PSE_QID_RLS) |
				     HW_PREP(PSE_C_OP, 1u) | HW_PREP(PSE_C_PID, PSE_PID_PLE_CTRL);
	for (uint32_t t = MACMON_PSE_SPIN; t && (R32(MT7996_PSE_C_EN_QUEUE) & PSE_C_BUSY); t--)
		;
}

static __attribute__((noinline)) uint32_t mac_mon_pse_dequeue(uint32_t pid, uint32_t qid)
{
	for (uint32_t t = MACMON_PSE_SPIN; t && (R32(MT7996_PSE_C_DE_QUEUE) & PSE_C_BUSY); t--)
		;
	if (R32(MT7996_PSE_C_DE_QUEUE) & PSE_C_BUSY)
		return PSE_C_FID_MASK;
	R32(MT7996_PSE_C_DE_QUEUE) = PSE_C_BUSY | HW_PREP(PSE_C_QID, qid) | HW_PREP(PSE_C_PID, pid);
	for (uint32_t t = MACMON_PSE_SPIN; t && (R32(MT7996_PSE_C_DE_QUEUE) & PSE_C_BUSY); t--)
		;
	if (R32(MT7996_PSE_C_DE_QUEUE) & PSE_C_BUSY)
		return PSE_C_FID_MASK;
	uint32_t fid = R32(MT7996_PSE_C_DE_QUEUE_FID) & PSE_C_FID_MASK;
	asm volatile("fence i, r" ::: "memory");
	return fid;
}

static __attribute__((noinline)) void mac_mon_drain_all(uint32_t limit)
{
	static const uint8_t qs[5][2] = {
		{ PSE_PID_CPU, 0 }, { PSE_PID_HIF, 2 }, { PSE_PID_HIF, 3 },
		{ PSE_PID_HIF, 6 }, { PSE_PID_HIF, 12 },
	};
	for (uint32_t i = 0; i < 5u; i++) {
		for (uint32_t n = 0; n < limit; n++) {
			uint32_t fid = mac_mon_pse_dequeue(qs[i][0], qs[i][1]);
			if (fid == PSE_C_FID_MASK)
				break;
			mac_mon_pse_release(fid);
		}
	}
}

static uint32_t mac_mon_next_pri(uint32_t cur, uint32_t mask)
{
	mask &= 0xffu;
	if (!mask)
		mask = 0xffu;
	for (uint32_t step = 1u; step <= 8u; step++) {
		uint32_t p = (cur + step) & 7u;
		if (mask & (1u << p))
			return p;
	}
	return 0u;
}

/* 2.05 us zero-PLL primary-20 subband switch on band 1 (5 GHz) or band 2 (6 GHz). */
static __attribute__((noinline)) void mac_mon_set_pri(struct mac_mon *m, uint32_t band, uint32_t pri)
{
	uint32_t lo = R32(band == 1u ? MT7996_PROBE_MACMON_B1_LO_MHZ : MT7996_PROBE_MACMON_B2_LO_MHZ);
	uint32_t freq, ch, v;

	if (lo < 70u)
		lo = (band == 1u) ? 5250u : 6105u;
	freq = lo - 70u + 20u * (pri & 7u);
	/* 6 GHz RMAC_CHFREQ uses Connac3 hw index 181 + (ch - 1) / 4 (phy_chan.h:376). */
	ch = (band == 1u) ? (freq > 5000u ? (freq - 5000u) / 5u : 36u)
			  : (freq >= 5955u ? 181u + (freq - 5955u) / 20u : 181u);

	v = R32(MT7996_PHY_BN_MODE(band));
	R32(MT7996_PHY_BN_MODE(band)) = (v & ~MT7996_PHY_BN_MODE_PRI) | HW_PREP(MT7996_PHY_BN_MODE_PRI, pri & 7u);
	v = R32(MT7996_TMAC_TFCR0(band));
	R32(MT7996_TMAC_TFCR0(band)) = (v & ~TMAC_TFCR0_PRIM20M_CH) | HW_PREP(TMAC_TFCR0_PRIM20M_CH, pri & 7u);
	v = R32(MT7996_RMAC_CHFREQ(band));
	R32(MT7996_RMAC_CHFREQ(band)) = (v & ~RMAC_CHFREQ_CH) | HW_PREP(RMAC_CHFREQ_CH, ch & 0xffu);

	if (band == 1u) {
		m->b1_pri = pri & 7u;
		m->b1_freq = freq;
		R32(MT7996_PROBE_MACMON_B1_CUR_FREQ) = freq;
		R32(MT7996_PROBE_MACMON_HOPS_5G) = R32(MT7996_PROBE_MACMON_HOPS_5G) + 1u;
	} else {
		m->b2_pri = pri & 7u;
		m->b2_freq = freq;
		R32(MT7996_PROBE_MACMON_B2_CUR_FREQ) = freq;
		R32(MT7996_PROBE_MACMON_HOPS_6G) = R32(MT7996_PROBE_MACMON_HOPS_6G) + 1u;
	}
}

static __attribute__((noinline)) void mac_mon_band_enable(struct mac_mon *m, uint32_t band)
{
	uint32_t rfcr = RMAC_RFCR_DROP_FCSFAIL | RMAC_RFCR_DROP_CTL_RSV | RMAC_RFCR_DROP_CTS |
			RMAC_RFCR_DROP_RTS | RMAC_RFCR_DROP_NDPA | RMAC_RFCR_DROP_UNWANTED_CTL;
	uint32_t v;

	R32(MT7996_UMAC_BAND_EN) = R32(MT7996_UMAC_BAND_EN) | UMAC_BAND_EN_BAND(band);
	if (band == 2u)
		R32(MT7996_LMAC_BN2_MISC) = R32(MT7996_LMAC_BN2_MISC) | LMAC_BN2_MISC_RX_EN;
	/* Always receive-only: force TX_DIS=1, RX_DIS=0. */
	v = R32(MT7996_LMAC_ARB_SCR(band));
	R32(MT7996_LMAC_ARB_SCR(band)) = (v | MT7996_LMAC_ARB_SCR_TX_DIS) & ~MT7996_LMAC_ARB_SCR_RX_DIS;
	R32(MT7996_RMAC_RFCR(band)) = rfcr;
	R32(MT7996_RMAC_RFCR1(band)) = RMAC_RFCR1_DROP_CTL_ALL;
	R32(MT7996_DMA_DCR0(band)) = R32(MT7996_DMA_DCR0(band)) | DMA_DCR0_RXD_G3_EN;

	uint32_t mask = R32(band == 1u ? MT7996_PROBE_MACMON_B1_PRI_MASK : MT7996_PROBE_MACMON_B2_PRI_MASK);
	mac_mon_set_pri(m, band, mac_mon_next_pri(7u, mask));
	R32(MT7996_ARB_RQCR(band)) = ARB_RQCR_RX_START;
}

static inline void mac_mon_init(struct mac_mon *m)
{
	m->active = 0u;
	m->wr_idx = 0u;
	m->b1_pri = 0u;
	m->b2_pri = 0u;
	m->b1_freq = 0u;
	m->b2_freq = 0u;
	m->b1_paused = 0u;
	m->b2_paused = 0u;
	m->hop_at = rdcycle();
	m->poll_cnt = 0u;
	R32(MT7996_PROBE_MACMON_STATE) = 0u;
}

static __attribute__((noinline)) void mac_mon_stop(struct mac_mon *m)
{
	if (!m->active)
		return;
	if (m->active & MT7996_PROBE_MACMON_EN_B1)
		R32(MT7996_ARB_RQCR(1u)) = 0u;
	if (m->active & MT7996_PROBE_MACMON_EN_B2)
		R32(MT7996_ARB_RQCR(2u)) = 0u;
	mac_mon_drain_all(1024u);
	m->active = 0u;
	R32(MT7996_PROBE_MACMON_PSE_FREE) = R32(MT7996_PSE_FREEPG_CNT) & PSE_FREEPG_CNT_FREE;
	asm volatile("fence w, w" ::: "memory");
	R32(MT7996_PROBE_MACMON_STATE) = 0u;
}

/* Parse one dequeued PSE management frame and push a compact record into the SRAM ring. */
static __attribute__((noinline)) void mac_mon_push_fid(struct mac_mon *m, uint32_t fid)
{
	uint32_t base = MT7996_MCU_PSE_FRAME(fid);
	uint32_t rxd0 = R32(base + 0u);
	uint32_t rxd1 = R32(base + 4u);
	uint32_t rxd2 = R32(base + 8u);
	uint32_t rxd3 = R32(base + 12u);
	uint32_t rx_len = rxd0 & 0xffffu;
	uint32_t pkt_type = (rxd0 >> 27) & 0x1fu;
	uint32_t band = (rxd1 >> 27) & 0x3u;

	if (pkt_type != 2u || (band != 1u && band != 2u) || (rxd3 & (1u << 24))) {
		R32(MT7996_PROBE_MACMON_DATA_DROPS) = R32(MT7996_PROBE_MACMON_DATA_DROPS) + 1u;
		return;
	}
	if ((band == 1u && m->b1_paused) || (band == 2u && m->b2_paused))
		return;

	/* Connac3 RXD group layout (mt7996/mac.c): 32B base, G4(16B), G1(16B), G2(16B), G3(16B), G5(96B). */
	uint32_t ofs = 32u;
	int8_t rssi = -128;
	uint8_t rate_500k = 12u;

	if (rxd1 & (1u << 19))	/* GROUP_4 */
		ofs += 16u;
	if (rxd1 & (1u << 16))	/* GROUP_1 */
		ofs += 16u;
	if (rxd1 & (1u << 17))	/* GROUP_2 */
		ofs += 16u;
	if (rxd1 & (1u << 18)) {	/* GROUP_3: P-RXV */
		if (ofs + 16u <= rx_len) {
			uint32_t v0 = R32(base + ofs);
			uint32_t v2 = R32(base + ofs + 8u);
			uint32_t v3 = R32(base + ofs + 12u);
			int best = -128;
			for (uint32_t c = 0; c < 4u; c++) {
				uint32_t rcpi = (v3 >> (c * 8u)) & 0xffu;
				if (rcpi > 0u && rcpi < 220u) {
					int dbm = (int)(rcpi >> 1) - 110;
					if (dbm > best)
						best = dbm;
				}
			}
			rssi = (int8_t)best;
			rate_500k = mac_mon_ofdm_rate(v0, v2);
		}
		ofs += 16u;
	}
	if (rxd1 & (1u << 20))		/* GROUP_5: C-RXV */
		ofs += 96u;
	ofs += ((rxd2 >> 13) & 0x7u) * 2u;	/* HDR_OFFSET padding */
	if (ofs >= rx_len) {
		R32(MT7996_PROBE_MACMON_DATA_DROPS) = R32(MT7996_PROBE_MACMON_DATA_DROPS) + 1u;
		return;
	}
	uint32_t flen = rx_len - ofs;
	if (flen < 14u || flen > MT7996_PROBE_MACMON_MAX_FRAME) {
		R32(MT7996_PROBE_MACMON_DATA_DROPS) = R32(MT7996_PROBE_MACMON_DATA_DROPS) + 1u;
		return;
	}

	/* Read first two bytes (Frame Control): management frames have Type (bits [3:2]) == 0. */
	uint32_t w_fc = R32(base + (ofs & ~3u));
	uint32_t fc = (ofs & 2u) ? (w_fc >> 16) : (w_fc & 0xffffu);
	if ((fc & 0x0cu) != 0u) {
		R32(MT7996_PROBE_MACMON_DATA_DROPS) = R32(MT7996_PROBE_MACMON_DATA_DROPS) + 1u;
		return;
	}

	/* Determine channel centre frequency in MHz from RMAC-stamped RXD3[15:8], else current pri. */
	uint32_t ch = (rxd3 >> 8) & 0xffu;
	uint32_t freq;
	if (band == 1u) {
		freq = (ch >= 32u && ch <= 196u) ? (5000u + ch * 5u) : m->b1_freq;
	} else if (ch >= 181u && ch <= 239u) {
		freq = 5955u + (ch - 181u) * 20u;
	} else {
		freq = m->b2_freq;
	}

	/* Reserve contiguous space in the lock-free SRAM ring (4-byte aligned records).
	 * Always keep >= 4 bytes spare so wr == rd unambiguously means empty. */
	uint32_t pad = (flen + 3u) & ~3u;
	uint32_t need = MT7996_PROBE_MACMON_REC_HDR_BYTES + pad;
	uint32_t wr = m->wr_idx;
	uint32_t rd = R32(MT7996_PROBE_MACMON_RD_IDX);
	if (rd >= MT7996_PROBE_MACMON_RING_SIZE || (rd & 3u))
		rd = 0u;

	if (wr + need > MT7996_PROBE_MACMON_RING_SIZE) {
		/* Wrap to 0: need rd > need so [0, need) leaves >= 4B before rd. */
		if (rd <= need) {
			R32(MT7996_PROBE_MACMON_RING_DROPS) = R32(MT7996_PROBE_MACMON_RING_DROPS) + 1u;
			return;
		}
		if (wr + 4u <= MT7996_PROBE_MACMON_RING_SIZE)
			R32(MT7996_PROBE_MACMON_RING_BASE + wr) = MT7996_PROBE_MACMON_WRAP_MAGIC;
		wr = 0u;
	} else if ((wr + need == MT7996_PROBE_MACMON_RING_SIZE && rd == 0u) ||
		   (wr < rd && wr + need >= rd)) {
		R32(MT7996_PROBE_MACMON_RING_DROPS) = R32(MT7996_PROBE_MACMON_RING_DROPS) + 1u;
		return;
	}

	uint32_t dst = MT7996_PROBE_MACMON_RING_BASE + wr;
	uint32_t ts_cycles = rdcycle();
	R32(dst + 0u) = MT7996_PROBE_MACMON_REC_MAGIC | (band << 16) | flen;
	R32(dst + 4u) = (freq & 0xffffu) | ((uint32_t)(uint8_t)rssi << 16) | ((uint32_t)rate_500k << 24);
	R32(dst + 8u) = ts_cycles;

	/* Copy frame payload words from PSE frame port (handles 2-byte unaligned hdr_ofs cleanly
	 * without reading past rx_len across a 256-byte PSE page boundary). */
	uint32_t words = pad >> 2;
	if (!(ofs & 3u)) {
		uint32_t src = base + ofs;
		for (uint32_t i = 0; i < words; i++)
			R32(dst + 12u + i * 4u) = R32(src + i * 4u);
	} else {
		uint32_t src = base + (ofs & ~3u);
		uint32_t prev = R32(src);
		for (uint32_t i = 0; i < words; i++) {
			uint32_t next = ((i + 1u) * 4u < flen + 2u) ? R32(src + (i + 1u) * 4u) : 0u;
			R32(dst + 12u + i * 4u) = (prev >> 16) | (next << 16);
			prev = next;
		}
	}

	wr += need;
	if (wr >= MT7996_PROBE_MACMON_RING_SIZE)
		wr = 0u;
	asm volatile("fence w, w" ::: "memory");
	m->wr_idx = wr;
	R32(MT7996_PROBE_MACMON_WR_IDX) = wr;
	if (band == 1u)
		R32(MT7996_PROBE_MACMON_RX_5G) = R32(MT7996_PROBE_MACMON_RX_5G) + 1u;
	else
		R32(MT7996_PROBE_MACMON_RX_6G) = R32(MT7996_PROBE_MACMON_RX_6G) + 1u;
}

/* One non-blocking step inside the stream producer's idle budget. At most 1 PSE frame per call. */
static __attribute__((noinline)) void mac_mon_step(struct mac_mon *m)
{
	uint32_t en = R32(MT7996_PROBE_MACMON_ENABLE) & (MT7996_PROBE_MACMON_EN_B1 | MT7996_PROBE_MACMON_EN_B2);

	if (!en) {
		if (m->active)
			mac_mon_stop(m);
		return;
	}

	if (en != m->active) {
		if (!m->active) {
			/* Transition OFF -> ON: clear MDP RX_HDR_TRANS_EN, reset ring & counters. */
			R32(MT7996_MDP_DCR0) = R32(MT7996_MDP_DCR0) & ~MDP_DCR0_RX_HDR_TRANS_EN;
			mac_mon_drain_all(1024u);
			m->wr_idx = 0u;
			R32(MT7996_PROBE_MACMON_RD_IDX) = 0u;
			R32(MT7996_PROBE_MACMON_WR_IDX) = 0u;
			R32(MT7996_PROBE_MACMON_RX_5G) = 0u;
			R32(MT7996_PROBE_MACMON_RX_6G) = 0u;
			R32(MT7996_PROBE_MACMON_RING_DROPS) = 0u;
			R32(MT7996_PROBE_MACMON_DATA_DROPS) = 0u;
			R32(MT7996_PROBE_MACMON_HOPS_5G) = 0u;
			R32(MT7996_PROBE_MACMON_HOPS_6G) = 0u;
			m->hop_at = rdcycle();
		}
		if ((en & MT7996_PROBE_MACMON_EN_B1) && !(m->active & MT7996_PROBE_MACMON_EN_B1))
			mac_mon_band_enable(m, 1u);
		else if (!(en & MT7996_PROBE_MACMON_EN_B1) && (m->active & MT7996_PROBE_MACMON_EN_B1))
			R32(MT7996_ARB_RQCR(1u)) = 0u;

		if ((en & MT7996_PROBE_MACMON_EN_B2) && !(m->active & MT7996_PROBE_MACMON_EN_B2))
			mac_mon_band_enable(m, 2u);
		else if (!(en & MT7996_PROBE_MACMON_EN_B2) && (m->active & MT7996_PROBE_MACMON_EN_B2))
			R32(MT7996_ARB_RQCR(2u)) = 0u;

		m->active = en;
		asm volatile("fence w, w" ::: "memory");
		R32(MT7996_PROBE_MACMON_STATE) = 1u;
		return;
	}

	/* Handle host LO-retune pause/resume cleanly without racing ARB_RQCR or PHY_BN_MODE. */
	if (m->active & MT7996_PROBE_MACMON_EN_B1) {
		uint32_t p1 = R32(MT7996_PROBE_MACMON_B1_PAUSE) != 0u;
		if (p1 != m->b1_paused) {
			m->b1_paused = p1;
			if (p1) {
				R32(MT7996_ARB_RQCR(1u)) = 0u;
			} else {
				uint32_t mask = R32(MT7996_PROBE_MACMON_B1_PRI_MASK);
				mac_mon_set_pri(m, 1u, mac_mon_next_pri(7u, mask));
				R32(MT7996_ARB_RQCR(1u)) = ARB_RQCR_RX_START;
			}
		}
	}
	if (m->active & MT7996_PROBE_MACMON_EN_B2) {
		uint32_t p2 = R32(MT7996_PROBE_MACMON_B2_PAUSE) != 0u;
		if (p2 != m->b2_paused) {
			m->b2_paused = p2;
			if (p2) {
				R32(MT7996_ARB_RQCR(2u)) = 0u;
			} else {
				uint32_t mask = R32(MT7996_PROBE_MACMON_B2_PRI_MASK);
				mac_mon_set_pri(m, 2u, mac_mon_next_pri(7u, mask));
				R32(MT7996_ARB_RQCR(2u)) = ARB_RQCR_RX_START;
			}
		}
	}

	/* Fast check of PSE empty flags: 2 MMIO reads when idle. */
	uint32_t q1 = R32(MT7996_PSE_QUEUE_EMPTY_1);
	uint32_t q0 = R32(MT7996_PSE_QUEUE_EMPTY);

	/* 1. Instantly discard data queues (HIF Q6 for Band 1, HIF Q12 for Band 2) to RLS Q. */
	if (!(q1 & PSE_QUEUE_EMPTY_1_HIF_Q(6u))) {
		uint32_t fid = mac_mon_pse_dequeue(PSE_PID_HIF, 6u);
		if (fid != PSE_C_FID_MASK) {
			mac_mon_pse_release(fid);
			R32(MT7996_PROBE_MACMON_DATA_DROPS) = R32(MT7996_PROBE_MACMON_DATA_DROPS) + 1u;
		}
		return;
	}
	if (!(q1 & PSE_QUEUE_EMPTY_1_HIF_Q(12u))) {
		uint32_t fid = mac_mon_pse_dequeue(PSE_PID_HIF, 12u);
		if (fid != PSE_C_FID_MASK) {
			mac_mon_pse_release(fid);
			R32(MT7996_PROBE_MACMON_DATA_DROPS) = R32(MT7996_PROBE_MACMON_DATA_DROPS) + 1u;
		}
		return;
	}

	/* 2. Dequeue one management frame from Band 1 (HIF Q2), Band 2 (HIF Q3) or Action (CPU Q0). */
	uint32_t fid = PSE_C_FID_MASK;
	if (!(q1 & PSE_QUEUE_EMPTY_1_HIF_Q(2u)))
		fid = mac_mon_pse_dequeue(PSE_PID_HIF, 2u);
	else if (!(q1 & PSE_QUEUE_EMPTY_1_HIF_Q(3u)))
		fid = mac_mon_pse_dequeue(PSE_PID_HIF, 3u);
	else if (!(q0 & PSE_QUEUE_EMPTY_CPU_Q0))
		fid = mac_mon_pse_dequeue(PSE_PID_CPU, 0u);

	if (fid != PSE_C_FID_MASK) {
		mac_mon_push_fid(m, fid);
		mac_mon_pse_release(fid);
		return;
	}

	/* 3. Periodic health update & 2.05 us primary-20 subband hopper. */
	if (!(++m->poll_cnt & 255u)) {
		R32(MT7996_PROBE_MACMON_PSE_FREE) = R32(MT7996_PSE_FREEPG_CNT) & PSE_FREEPG_CNT_FREE;
		uint32_t dwell_ms = R32(MT7996_PROBE_MACMON_DWELL_MS);
		if (!dwell_ms || dwell_ms > 2000u)
			dwell_ms = MACMON_DEFAULT_DWELL_MS;
		uint32_t now = rdcycle();
		if (now - m->hop_at >= dwell_ms * (MT7996_MCU_CYCLES_PER_US * 1000u)) {
			m->hop_at = now;
			if ((m->active & MT7996_PROBE_MACMON_EN_B1) && !m->b1_paused) {
				uint32_t mask = R32(MT7996_PROBE_MACMON_B1_PRI_MASK);
				uint32_t next = mac_mon_next_pri(m->b1_pri, mask);
				if (next != m->b1_pri)
					mac_mon_set_pri(m, 1u, next);
			}
			if ((m->active & MT7996_PROBE_MACMON_EN_B2) && !m->b2_paused) {
				uint32_t mask = R32(MT7996_PROBE_MACMON_B2_PRI_MASK);
				uint32_t next = mac_mon_next_pri(m->b2_pri, mask);
				if (next != m->b2_pri)
					mac_mon_set_pri(m, 2u, next);
			}
		}
	}
}

#endif
