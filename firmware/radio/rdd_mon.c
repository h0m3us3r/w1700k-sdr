// SPDX-License-Identifier: MIT
/* Receive-only Band-0 WF4 (Die 0 MT7976GN k=4) DFS / RDD background radar pulse monitor.
 *
 * Linked in WM CRAM (shared by wm_main and the stream producer via MT7996_PROBE_RDD_STEP_FN /
 * MT7996_PROBE_RDD_SETTLE_FN so the 16 KiB ULM1 stream producer stays compact):
 *   - Uses Die 0 k=4's independent TTG PLL LO (2.4 GHz mult=2, 5.0-6.0 GHz mult=1) -> CONN_AFE0
 *     5th ADC -> Band 0 B0_C4 CSD / BGRX / RDD1 -> PHY AHB bridge -> SYSRAM 0x0041f400..0x0041f600.
 *   - Strictly receive-only: never enables any TX block or FEM TX pin (k=4 0x010 = 0x0003fbcb).
 *   - All A-die SPI accesses are non-blocking (1 transfer step per idle call, only when ctl is
 *     idle) so the 160/320 Msps ICAP0 stream never overruns.
 *   - Copies new 64-bit hardware pulse descriptors from SYSRAM into the lock-free SPSC ring at
 *     MT7996_PROBE_RDD_RING_BASE (0x0090b5c0), readable by the host via W1700K_SDR_CTL.
 */
#include <stdint.h>

#include "hw/adie/adie.h"
#include "hw/mt7996/conn.h"
#include "hw/mt7996/mcu_map.h"
#include "hw/mt7996/phy.h"
#include "hw/mt7996/phy_chan.h"
#include "hw/mt7996/probe_page.h"
#include "../stream/adie_spi.h"
#include "radio_cmd.h"
#include "rdd_mon.h"

_Static_assert(MT7996_PROBE_RDD_BASE >=
	       MT7996_PROBE_OCC_REPORT + 4u * MT7996_PROBE_OCC_REPORT_WORDS,
	       "RDD mailbox overlaps OCC_REPORT");
_Static_assert(MT7996_PROBE_RDD_END <= MT7996_PROBE_OCC_TX_RING,
	       "RDD ring overlaps OCC_TX_RING");

#define RDD_AHB_START		MT7996_WM_SYSRAM_RDD2_BUF			/* 0x0041f400 */
#define RDD_AHB_SIZE		MT7996_WM_SYSRAM_RDD_BUF_SIZE			/* 0x200 = 64 x 8B */
#define RDD_AHB_END		(RDD_AHB_START + RDD_AHB_SIZE)			/* 0x0041f600 */
#define RDD_DEFAULT_DWELL_MS	500u
#define RDD_SETTLE_US		3000u
#define RDD_TEST_W0		0xccccddddu
#define RDD_TEST_W1		0xaaaabbbbu

#define RDD_AREG(k, idx)	(HW_PREP(MT7996_PROBE_CTL_AREG_DIE, 0u) | \
				 HW_PREP(MT7996_PROBE_CTL_AREG_K, (k)) | \
				 HW_PREP(MT7996_PROBE_CTL_AREG_INDEX, (idx)))

/* 5 GHz UNII-2A (ch 52-64) + UNII-2C (ch 100-144) DFS channel sweep (MHz). */
static const uint16_t rdd_dfs_plan[] = {
	5260u, 5280u, 5300u, 5320u,
	5500u, 5540u, 5580u, 5620u, 5660u, 5700u,
};
#define RDD_DFS_PLAN_LEN	(sizeof(rdd_dfs_plan) / sizeof(rdd_dfs_plan[0]))

enum rdd_phase {
	RDD_PH_OFF = 0,
	RDD_PH_START_SPI = 1,
	RDD_PH_TUNE_SPI = 2,
	RDD_PH_SETTLE = 3,
	RDD_PH_RUN = 4,
	RDD_PH_STOP_SPI = 5,
};

struct rdd_spi_op {
	uint32_t reg;
	uint32_t val;
	uint8_t is_or;		/* 1 = read-modify-write (old | val), 0 = plain write */
};

static struct rdd_mon_state {
	uint8_t phase;
	uint8_t spi_state;	/* 0=idle, 2=busy(rd), 3=busy(wr) */
	uint8_t op_idx;
	uint8_t op_cnt;
	uint8_t plan_idx;
	uint8_t band_5g;
	uint8_t tp_phase;	/* 0=idle, 1=test_en held, 2=det_pulse held */
	uint16_t cur_freq;
	uint32_t spi_from, spi_status, spi_busy, spi_rd;
	uint32_t wait_from;
	uint32_t tp_from;
	uint32_t hop_at;
	uint32_t poll_cnt;
	uint32_t hw_rd;		/* next unread byte addr in [RDD_AHB_START, RDD_AHB_END) */
	uint32_t wr_idx;	/* next slot in [0, MT7996_PROBE_RDD_RING_SLOTS) */
	uint32_t seq;
	struct rdd_spi_op ops[12];
} g_rdd;

static uint32_t rdd_ttg_word(uint32_t freq_mhz)
{
	/* MT7976 TTG PLL: 80 MHz PFD; 5 GHz mult=1, 2.4 GHz mult=2. */
	uint32_t vco = freq_mhz >= 4000u ? freq_mhz : freq_mhz * 2u;
	uint32_t n_int = vco / 80u;
	uint32_t rem = vco % 80u;
	uint32_t frac = (uint32_t)((((uint64_t)rem << 24) + 40u) / 80u);

	return (n_int << 24) | (frac & 0x00ffffffu);
}

static uint16_t rdd_clamp_freq(uint32_t req, uint8_t plan_idx)
{
	if (req >= 5000u && req <= 6000u)
		return (uint16_t)req;
	if (req >= 2400u && req <= 2484u)
		return (uint16_t)req;
	return rdd_dfs_plan[plan_idx % RDD_DFS_PLAN_LEN];
}

void rdd_mon_init(void)
{
	for (uint32_t i = 0; i < sizeof(g_rdd); i++)
		((uint8_t *)&g_rdd)[i] = 0u;
	for (uint32_t i = 0; i < MT7996_PROBE_RDD_HDR_WORDS; i++)
		R32(MT7996_PROBE_RDD_BASE + 4u * i) = 0u;
	R32(MT7996_PROBE_RDD_DWELL_MS) = RDD_DEFAULT_DWELL_MS;
	R32(MT7996_PROBE_RDD_AHB_DONE) = RDD_AHB_START;
	R32(MT7996_PROBE_RDD_STEP_FN) = (uint32_t)(uintptr_t)rdd_mon_step;
	R32(MT7996_PROBE_RDD_SETTLE_FN) = (uint32_t)(uintptr_t)rdd_mon_settle;
	asm volatile("fence w, w" ::: "memory");
	R32(MT7996_PROBE_RDD_MAGIC) = MT7996_PROBE_RDD_MAGIC_VAL;
}

static inline void rdd_wf(uint32_t addr, uint32_t mask, uint32_t val)
{
	R32(addr) = (R32(addr) & ~mask) | HW_PREP(mask, val);
}

/* Arm Band-0 BGRX + RDD1 + AHB bridge into SYSRAM 0x0041f400..0x0041f600
 * (matches MediaTek rdmRddStart / chanset_bgrx_start). */
static void rdd_hw_arm_ahb(struct rdd_mon_state *r)
{
	R32(MT7996_WF_TOP_ON_SLPPROT_REQ2) = WF_TOP_ON_SLPPROT_REQ2_RDD_START;
	R32(MT7996_PHY_AHB_TOP(0u)) = 0x80000080u;
	R32(MT7996_PHY_AHB_TOP(0u)) = 0x00000080u;
	R32(MT7996_PHY_AHB_CFG0(0u, 1u)) = 0x000000f0u;
	R32(MT7996_PHY_AHB_CFG0(0u, 2u)) = 0x000000f0u;
	R32(MT7996_PHY_AHB_ISR(0u)) = 0u;

	for (uint32_t a = RDD_AHB_START; a < RDD_AHB_END; a += 4u)
		R32(a) = 0u;

	/* Detector routing + PHY control + RDD reset pulse. */
	rdd_wf(MT7996_PHY_RDD_TOP12(0u, 1u), MT7996_PHY_RDD_TOP12_ANT_SEL, 4u);
	rdd_wf(MT7996_PHY_BN_CTRL0(0u), MT7996_PHY_BN_CTRL0_F28_24, MT7996_CHSET_BGRX_CTRL0_ON);
	rdd_wf(MT7996_PHY_BN_CTRL0(0u), MT7996_PHY_BN_CTRL0_F20_16, MT7996_CHSET_BGRX_CTRL0_ON);
	R32(MT7996_PHY_RST_CTRL(MT7996_CHSET_BGRX_RST_BAND)) |= MT7996_PHY_RST_RDD;
	R32(MT7996_PHY_RST_CTRL(MT7996_CHSET_BGRX_RST_BAND)) &= ~MT7996_PHY_RST_RDD;

	/* Arm AHB client 1 (RDD1) + client 2 stall, enable AHB bridge. */
	R32(MT7996_PHY_AHB_START(0u, 1u)) = RDD_AHB_START;
	R32(MT7996_PHY_AHB_END(0u, 1u)) = RDD_AHB_END;
	R32(MT7996_PHY_AHB_CFG0(0u, 2u)) = 0x00000018u;
	R32(MT7996_PHY_AHB_CFG0(0u, 1u)) = 0x00000019u;
	R32(MT7996_PHY_AHB_ISR(0u)) = MT7996_PHY_AHB_ISR_ENABLE(1u);
	R32(MT7996_PHY_AHB_TOP(0u)) = 0x00000081u;

	/* Clocks & BGRX front-end enables + monitor chain 4 gain. */
	R32(MT7996_PHY_BN_CLK0(0u)) |= MT7996_PHY_BN_CLK_B8 | HW_BIT(29);
	R32(MT7996_PHY_BN_CLK1(0u)) |= MT7996_PHY_BN_CLK_B8 | HW_BIT(29);
	R32(MT7996_PHY_BN_BGRX_EN(0u)) |= MT7996_PHY_BN_BGRX_EN_ON;
	R32(MT7996_PHY_BGRX_FE) = (R32(MT7996_PHY_BGRX_FE) & ~MT7996_PHY_BGRX_FE_F14_9) |
				  MT7996_PHY_BGRX_FE_EN24 | MT7996_PHY_BGRX_FE_EN25 | MT7996_PHY_BGRX_FE_EN15;
	R32(MT7996_PHY_BN_BGRX(0u)) = 0x10001031u;
	R32(MT7996_PHY_BGRX_FE0) |= MT7996_PHY_BGRX_FE0_EN;

	rdd_wf(MT7996_PHY_AGC_RFDGC(0u, 4u), MT7996_PHY_AGC_RFDGC_A_GAIN, MT7996_CHSET_BGRX_RFDGC);
	R32(MT7996_PHY_RXGAIN(0u, 4u)) |= MT7996_PHY_RXGAIN_A_EN;
	rdd_wf(MT7996_PHY_RXGAIN(0u, 4u), MT7996_PHY_RXGAIN_A_LNA, MT7996_PHY_RXGAIN_LNA_UH);
	rdd_wf(MT7996_PHY_RXGAIN(0u, 4u), MT7996_PHY_RXGAIN_A_LPF, MT7996_CHSET_BGRX_LPF);
	R32(MT7996_PHY_AGC_CAGC(0u, 4u)) |= MT7996_PHY_AGC_CAGC_SW_EN;
	rdd_wf(MT7996_PHY_AGC_CAGC(0u, 4u), MT7996_PHY_AGC_CAGC_SW_STATE, MT7996_CHSET_BGRX_CAGC_STATE);

	rdd_wf(MT7996_PHY_BGRX_307C(0u), MT7996_PHY_BGRX_307X_VAL, MT7996_CHSET_BGRX_307X_ON);
	rdd_wf(MT7996_PHY_BGRX_3078(0u), MT7996_PHY_BGRX_307X_VAL, MT7996_CHSET_BGRX_307X_ON);
	R32(MT7996_PHY_CSI_CLK0(0u)) |= MT7996_PHY_CSI_CLK_EN | MT7996_CHSET_BGRX_CSI_CLK;
	R32(MT7996_PHY_CSI_CLK1(0u)) |= MT7996_PHY_CSI_CLK_EN | MT7996_CHSET_BGRX_CSI_CLK;
	R32(MT7996_PHY_BGRX_EN(0u)) |= MT7996_PHY_BGRX_EN_ON;

	R32(MT7996_PHY_BGRX_5DF4(0u)) |= MT7996_PHY_BGRX_5DF4_B30 | MT7996_PHY_BGRX_5DF4_B31;
	R32(MT7996_PHY_RDD_2148(0u)) &= ~MT7996_PHY_RDD_2148_B20;
	R32(MT7996_PHY_BGRX_5DF4(0u)) &= ~(MT7996_PHY_BGRX_5DF4_B30 | MT7996_PHY_BGRX_5DF4_B31);

	R32(MT7996_PHY_MISC_CTRL(0u)) |= MT7996_PHY_MISC_RDD1_WAKEUP | MT7996_PHY_MISC_RDD1_ERROR;
	rdd_wf(MT7996_PHY_BGRX_CFG(0u), MT7996_PHY_BGRX_CFG_F6_4, 0u);
	rdd_wf(MT7996_PHY_RX_CTRL1(0u), MT7996_PHY_RX_CTRL1_IPI_EN, MT7996_CHSET_BGRX_IPI_EN);
	R32(MT7996_PHY_BGRX_CFG(0u)) = (R32(MT7996_PHY_BGRX_CFG(0u)) & ~MT7996_PHY_BGRX_CFG_B7) |
				       MT7996_PHY_BGRX_CFG_B9 | MT7996_PHY_BGRX_CFG_B8;

	R32(MT7996_PHY_RDD_TOP5(0u, 1u)) = 0x108f1080u;
	R32(MT7996_PHY_RDD_TOP5(0u, 1u)) = 0x008f1080u;

	r->hw_rd = RDD_AHB_START;
	r->tp_phase = 0u;
	R32(MT7996_PROBE_RDD_AHB_DONE) = RDD_AHB_START;
}

static void rdd_hw_disarm_ahb(void)
{
	R32(MT7996_PHY_AHB_TOP(0u)) = 0x00000080u;
	R32(MT7996_PHY_AHB_ISR(0u)) = 0u;
	R32(MT7996_PHY_AHB_CFG0(0u, 1u)) = 0x000000f0u;
	R32(MT7996_PHY_AHB_CFG0(0u, 2u)) = 0x000000f0u;
	R32(MT7996_PHY_BGRX_EN(0u)) = 0u;
	R32(MT7996_PHY_BN_BGRX_EN(0u)) = 0u;
}

static void rdd_queue_start(struct rdd_mon_state *r, uint16_t freq)
{
	uint8_t is5g = freq >= 4000u ? 1u : 0u;
	uint8_t n = 0;

	r->cur_freq = freq;
	r->band_5g = is5g;
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(ADIE_K_TOP, 0x000u), 0x0000ffefu, 0u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x011u), 0x80000000u, 0u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x101u), 0x00000001u, 1u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x122u), 0x02000000u, 1u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x000u), 0x88000000u, 0u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x105u), 0x80000000u, 0u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x605u), is5g ? 0x00010004u : 0x00010000u, 0u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x606u), is5g ? 0xc0020001u : 0xd0000000u, 0u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x003u), is5g ? 0xc0000000u : 0xe0000000u, 0u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x941u), rdd_ttg_word(freq), 0u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x010u), 0x0003fbcbu, 0u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x600u), 0x00010412u, 0u };
	r->op_idx = 0u;
	r->op_cnt = n;
	r->spi_state = 0u;
	r->phase = RDD_PH_START_SPI;
}

static void rdd_queue_tune(struct rdd_mon_state *r, uint16_t freq)
{
	uint8_t is5g = freq >= 4000u ? 1u : 0u;
	uint8_t n = 0;

	if (is5g != r->band_5g) {
		r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x605u), is5g ? 0x00010004u : 0x00010000u, 0u };
		r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x606u), is5g ? 0xc0020001u : 0xd0000000u, 0u };
		r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x003u), is5g ? 0xc0000000u : 0xe0000000u, 0u };
	}
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x941u), rdd_ttg_word(freq), 0u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x010u), 0x0003fbcbu, 0u };
	r->cur_freq = freq;
	r->band_5g = is5g;
	r->op_idx = 0u;
	r->op_cnt = n;
	r->spi_state = 0u;
	r->phase = RDD_PH_TUNE_SPI;
}

static void rdd_queue_stop(struct rdd_mon_state *r)
{
	uint8_t n = 0;

	rdd_hw_disarm_ahb();
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x000u), 0u, 0u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x105u), 0u, 0u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x600u), 0u, 0u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x010u), 0u, 0u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(4u, 0x011u), 0u, 0u };
	r->ops[n++] = (struct rdd_spi_op){ RDD_AREG(ADIE_K_TOP, 0x000u), 0x0000ffffu, 0u };
	r->op_idx = 0u;
	r->op_cnt = n;
	r->spi_state = 0u;
	r->phase = RDD_PH_STOP_SPI;
}

static int rdd_spi_tick(struct rdd_mon_state *r)
{
	if (r->op_idx >= r->op_cnt)
		return 1;
	struct rdd_spi_op *op = &r->ops[r->op_idx];
	struct adie_route rt;

	if (adie_route(op->reg, &rt))
		return -1;

	if (r->spi_state == 0u) {
		if (!ADIE_SEMA_GRANTED(R32(ADIE_SEMA_ACQ_MCU)))
			return 0;
		if (R32(rt.m + ADIE_SPI_STATUS) & rt.busy) {
			R32(ADIE_SEMA_REL_MCU) = ADIE_SEMA_REL_VAL;
			return 0;
		}
		adie_start(&rt, op->reg, op->is_or ? 1 : 0, op->val);
		r->spi_state = op->is_or ? 2u : 3u;
		r->spi_from = adie_rdcycle();
		r->spi_status = rt.m + ADIE_SPI_STATUS;
		r->spi_busy = rt.busy;
		r->spi_rd = rt.m + rt.rd;
		return 0;
	}

	if (R32(r->spi_status) & r->spi_busy) {
		if (adie_rdcycle() - r->spi_from > 1000u * MT7996_MCU_CYCLES_PER_US) {
			R32(ADIE_SEMA_REL_MCU) = ADIE_SEMA_REL_VAL;
			r->spi_state = 0u;
			return -1;
		}
		return 0;
	}

	if (r->spi_state == 2u) {
		uint32_t cur = R32(r->spi_rd);
		adie_start(&rt, op->reg, 0, cur | op->val);
		r->spi_state = 3u;
		r->spi_from = adie_rdcycle();
		return 0;
	}

	R32(ADIE_SEMA_REL_MCU) = ADIE_SEMA_REL_VAL;
	r->spi_state = 0u;
	r->op_idx++;
	return r->op_idx >= r->op_cnt ? 1 : 0;
}

static void rdd_drain_pulses(struct rdd_mon_state *r)
{
	uint32_t done = R32(MT7996_PHY_AHB_DONE_ADDR(0u, 1u));
	uint32_t csd = R32(0x830403e0u);

	R32(MT7996_PROBE_RDD_CSD_AGC) = csd;
	if (done < RDD_AHB_START || done > RDD_AHB_END || (done & 7u))
		return;
	uint32_t target = (done == RDD_AHB_END) ? RDD_AHB_START : done;
	if (target == r->hw_rd)
		return;

	uint32_t rd_slot = R32(MT7996_PROBE_RDD_RD_IDX) & (MT7996_PROBE_RDD_RING_SLOTS - 1u);
	uint32_t rssi_u8 = (csd >> 24) & 0xffu;
	uint32_t base_meta = (uint32_t)r->cur_freq | (rssi_u8 << 16) |
			     (r->band_5g ? MT7996_PROBE_RDD_META_5G : 0u);

	for (uint32_t n = 0; n < 8u && r->hw_rd != target; n++) {
		uint32_t w0 = R32(r->hw_rd);
		uint32_t w1 = R32(r->hw_rd + 4u);
		r->hw_rd += 8u;
		if (r->hw_rd >= RDD_AHB_END)
			r->hw_rd = RDD_AHB_START;

		if (!w0 && !w1)
			continue;

		uint32_t next_wr = (r->wr_idx + 1u) & (MT7996_PROBE_RDD_RING_SLOTS - 1u);
		if (next_wr == rd_slot) {
			R32(MT7996_PROBE_RDD_DROPS) = R32(MT7996_PROBE_RDD_DROPS) + 1u;
			continue;
		}
		uint32_t meta = base_meta;
		if (w0 == RDD_TEST_W0 && w1 == RDD_TEST_W1)
			meta |= MT7996_PROBE_RDD_META_TEST;
		uint32_t dst = MT7996_PROBE_RDD_RING_BASE + r->wr_idx * MT7996_PROBE_RDD_REC_BYTES;
		r->seq++;
		R32(dst + 0u) = w0;
		R32(dst + 4u) = w1;
		R32(dst + 8u) = meta;
		R32(dst + 12u) = r->seq;
		asm volatile("fence w, w" ::: "memory");
		r->wr_idx = next_wr;
		R32(MT7996_PROBE_RDD_WR_IDX) = r->wr_idx;
		R32(MT7996_PROBE_RDD_PULSES) = r->seq;
	}
	R32(MT7996_PROBE_RDD_AHB_DONE) = r->hw_rd;
}

void rdd_mon_settle(void)
{
	struct rdd_mon_state *r = &g_rdd;

	if (r->spi_state != 0u) {
		uint32_t t0 = adie_rdcycle();
		while (R32(r->spi_status) & r->spi_busy)
			if (adie_rdcycle() - t0 > 1000u * MT7996_MCU_CYCLES_PER_US)
				break;
		R32(ADIE_SEMA_REL_MCU) = ADIE_SEMA_REL_VAL;
		r->spi_state = 0u;
	}
}

void rdd_mon_step(int ctl_busy)
{
	struct rdd_mon_state *r = &g_rdd;
	uint32_t en = R32(MT7996_PROBE_RDD_ENABLE);
	int want = (en & MT7996_PROBE_RDD_EN_ON) != 0u;

	if (!want && r->phase == RDD_PH_OFF)
		return;

	if (r->phase == RDD_PH_START_SPI || r->phase == RDD_PH_TUNE_SPI || r->phase == RDD_PH_STOP_SPI) {
		if (ctl_busy && r->spi_state == 0u)
			return;
		int rc = rdd_spi_tick(r);
		if (rc == 0)
			return;
		if (rc < 0) {
			r->phase = RDD_PH_OFF;
			R32(MT7996_PROBE_RDD_STATE) = MT7996_PROBE_RDD_ST_ERROR;
			return;
		}
		if (r->phase == RDD_PH_STOP_SPI) {
			r->phase = RDD_PH_OFF;
			R32(MT7996_PROBE_RDD_STATE) = MT7996_PROBE_RDD_ST_OFF;
			return;
		}
		if (r->phase == RDD_PH_START_SPI)
			rdd_hw_arm_ahb(r);
		r->wait_from = adie_rdcycle();
		r->phase = RDD_PH_SETTLE;
		R32(MT7996_PROBE_RDD_CUR_FREQ) = r->cur_freq;
		return;
	}

	if (!want) {
		if (!ctl_busy)
			rdd_queue_stop(r);
		return;
	}

	if (r->phase == RDD_PH_OFF) {
		if (ctl_busy || !(R32(MT7996_PROBE_OWN_WM_RADIO_STATE) & RADIO_STATE_UP))
			return;
		r->plan_idx = 0u;
		r->wr_idx = 0u;
		r->seq = 0u;
		R32(MT7996_PROBE_RDD_RD_IDX) = 0u;
		R32(MT7996_PROBE_RDD_WR_IDX) = 0u;
		R32(MT7996_PROBE_RDD_PULSES) = 0u;
		R32(MT7996_PROBE_RDD_DROPS) = 0u;
		R32(MT7996_PROBE_RDD_HOPS) = 0u;
		R32(MT7996_PROBE_RDD_STATE) = MT7996_PROBE_RDD_ST_STARTING;
		rdd_queue_start(r, rdd_clamp_freq(R32(MT7996_PROBE_RDD_FREQ_MHZ), r->plan_idx));
		return;
	}

	if (r->phase == RDD_PH_SETTLE) {
		if (adie_rdcycle() - r->wait_from < RDD_SETTLE_US * MT7996_MCU_CYCLES_PER_US)
			return;
		r->phase = RDD_PH_RUN;
		r->hop_at = adie_rdcycle();
		R32(MT7996_PROBE_RDD_STATE) = MT7996_PROBE_RDD_ST_RUNNING;
		return;
	}

	if ((++r->poll_cnt & 63u) != 0u)
		return;

	if (r->tp_phase == 1u) {
		if (adie_rdcycle() - r->tp_from >= 50u * MT7996_MCU_CYCLES_PER_US) {
			R32(MT7996_PHY_RDD_TOP5(0u, 1u)) = 0xc0000101u;
			r->tp_from = adie_rdcycle();
			r->tp_phase = 2u;
		}
	} else if (r->tp_phase == 2u) {
		if (adie_rdcycle() - r->tp_from >= 50u * MT7996_MCU_CYCLES_PER_US) {
			R32(MT7996_PHY_RDD_TOP5(0u, 1u)) = 0x008f1080u;
			r->tp_phase = 0u;
		}
	} else if (en & MT7996_PROBE_RDD_EN_TEST_PULSE) {
		R32(MT7996_PROBE_RDD_ENABLE) = en & ~MT7996_PROBE_RDD_EN_TEST_PULSE;
		R32(MT7996_PHY_RDD_TOP5(0u, 1u)) = 0x80000101u;
		r->tp_from = adie_rdcycle();
		r->tp_phase = 1u;
	}

	rdd_drain_pulses(r);

	if (ctl_busy)
		return;
	uint32_t req = R32(MT7996_PROBE_RDD_FREQ_MHZ);
	if (req != 0u) {
		uint16_t target = rdd_clamp_freq(req, r->plan_idx);
		if (target != r->cur_freq) {
			R32(MT7996_PROBE_RDD_HOPS) = R32(MT7996_PROBE_RDD_HOPS) + 1u;
			rdd_queue_tune(r, target);
		}
		return;
	}
	uint32_t dwell_ms = R32(MT7996_PROBE_RDD_DWELL_MS);
	if (dwell_ms < 50u || dwell_ms > 10000u)
		dwell_ms = RDD_DEFAULT_DWELL_MS;
	uint32_t now = adie_rdcycle();
	if (now - r->hop_at >= dwell_ms * (MT7996_MCU_CYCLES_PER_US * 1000u)) {
		r->hop_at = now;
		r->plan_idx = (uint8_t)((r->plan_idx + 1u) % RDD_DFS_PLAN_LEN);
		R32(MT7996_PROBE_RDD_HOPS) = R32(MT7996_PROBE_RDD_HOPS) + 1u;
		rdd_queue_tune(r, rdd_dfs_plan[r->plan_idx]);
	}
}
