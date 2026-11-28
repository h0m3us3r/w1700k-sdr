/* SPDX-License-Identifier: MIT */
/* The guard: which raw ops of a host's program the control interpreter does not run on a locked
 * WM (ctl.h). What they would reach lets the radio transmit, programs an eFuse, or is an access
 * the headers mark HAZARD because it wedges a die or the MCU until a power cycle; or it is a die
 * this board's bring-up leaves alone (the W1701K's MT7975), of which only the two reads that
 * identify it are made, or that MT7975 under the bring-up asked for it, judged by its own map.
 *
 * It is a list of what is known to be dangerous, not of everything that could be: a register
 * nobody has understood yet is not on it. Nothing here touches hardware, so the list is tested
 * as it is on the host (tests/guard_check.c).
 */
#ifndef STREAM_GUARD_H
#define STREAM_GUARD_H

#include <stdint.h>

#include "hw/adie/adie.h"
#include "hw/adie/mt7975.h"
#include "hw/adie/mt7976.h"
#include "hw/adie/rfmodes.h"
#include "hw/mt7996/cap_route.h"
#include "hw/mt7996/conn.h"
#include "hw/mt7996/phy_cal.h"
#include "hw/mt7996/probe_page.h"
#include "hw/mt7996/secure.h"

#include "../radio/radio_cmd.h"

/* An MCU address a host's program does not reach: `write` with the bits `set` it would set. */
static int ctl_mmio_denied(uint32_t addr, int write, uint32_t set)
{
	addr &= ~3u;
	/* The eFuse controller (secure.h: a write of 0x400000c0 programs a fuse) and the CONN
	 * semaphores (conn.h: a read is an acquire, and semaphore 12 held by a stranger ends every
	 * A-die access): neither read nor written. */
	if (addr - MT7996_EFUSE_CTRL_BASE < 0x1000u || addr - MT7996_CONN_SEMA_BASE < 0x400u)
		return 1;
	if (!write)
		return 0;
	/* The MAC's transmit and receive disables: the radio code's alone (radio.c). */
	if (addr == MT7996_LMAC_ARB_SCR(0) || addr == MT7996_LMAC_ARB_SCR(1) || addr == MT7996_LMAC_ARB_SCR(2))
		return 1;
	/* A capture route grant (cap_route.h HAZARD: the MCU hangs). */
	if (addr == MT7996_CAP_ROUTE(0x00) || addr == MT7996_CAP_ROUTE(0x08))
		return set != 0;
	if (addr == MT7996_CAP_ROUTE(0x04))
		return (set & 0x00ffffffu) != 0;
	return 0;
}

/* The same for an A-die register (die << 16 | k << 12 | index). */
static int ctl_adie_denied(uint32_t reg, int write, uint32_t set, int whole, uint32_t value)
{
	uint32_t k = HW_GET(MT7996_PROBE_CTL_AREG_K, reg), index = HW_GET(MT7996_PROBE_CTL_AREG_INDEX, reg);

	/* A raw chip-select: the "BT" and "GPS" selects are reached no other way, and a read of
	 * the latter blanks a die (adie.h HAZARDS). */
	if (k >= MT7996_PROBE_CTL_AREG_K_RAW_CS && k < ADIE_K_TOP)
		return 1;
	if (!write)	/* adie.h HAZARDS: reads that wedge a die's SPI until a power cycle */
		return (k == ADIE_K_TOP && index - 0x200u < 0x100u) || (k == 1 && index == 0x5aau);
	if (k < ADIE_NUM_K_WF)	/* a chain's transmit blocks and transmit detectors (rfmodes.h) */
		return index == ADIE_CHAIN_EN &&
		       (set & (ADIE_CHAIN_EN_TX_MASK | ADIE_CHAIN_EN_TXDET_A | ADIE_CHAIN_EN_TXDET_B)) != 0;
	/* TOP: the external front end's and antenna switches' pins (adie.h, mt7976.h), and the
	 * two words whose zeroing makes an MT7977 keep no later write (adie.h HAZARDS). */
	if ((index >= ADIE_TOP_FEM_490 && index <= ADIE_TOP_FEM_4A6) || index == MT7976_TOP_FEM)
		return 1;
	return whole && !value && (index == 0x060u || index == 0x664u);
}

/* The W1701K's MT7975 (die 0) once a bring-up of it was asked (radio_cmd.h RADIO_STATE_MT7975),
 * judged by its own map (hw/adie/mt7975.h), and `off` while band 0 is still off (stages TOP and
 * INIT, RADIO_STATE_OFF(0)):
 *   - no bank above k 3 (the die has none) and no index that is not a multiple of 4 (not a
 *     register on its byte-addressed map), read or written;
 *   - TOP 0x200..0x2ff neither read (adie.h HAZARDS) nor written (its TOP init's 0x2c4 / 0x2c8 are
 *     MediaTek's values, the firmware's alone);
 *   - while off, only reads: the census read every other register at power-on with no harm
 *     [measured], so the stages' results can be read back on a locked WM;
 *   - on: no write to the analog-interface nibbles TOP 0x070 (on the MT7976 a chain's transmit
 *     test mode, rfmodes.h), none to the transmit template 0x1d8, and none that sets a transmit
 *     block or detector of the MT7976's encoding in another chain-state word (MT7975_IS_CHAIN_STATE,
 *     MT7975_CHAIN_STATE_TX_BITS: bits 2 and 20 included, which this die's standby and receive
 *     templates also have; mt7975.h says why the rule stays that strict).
 * `value` is what a write writes (an ARMW's write: the word it computed). */
static int ctl_mt7975_denied(uint32_t k, uint32_t index, int read, uint32_t value, int off)
{
	if ((k >= MT7975_NUM_CHAINS && k != ADIE_K_TOP) || index % MT7975_INDEX_ALIGN)
		return 1;
	if (k == ADIE_K_TOP && index - ADIE_TOP_NOREAD_FIRST <= ADIE_TOP_NOREAD_LAST - ADIE_TOP_NOREAD_FIRST)
		return 1;
	if (read)
		return 0;
	if (off)
		return 1;
	if (k == ADIE_K_TOP)
		return index == ADIE_TOP_CHAIN_IF;
	if (index == MT7975_CHAIN_STATE_TX)
		return 1;
	return MT7975_IS_CHAIN_STATE(index) && (value & MT7975_CHAIN_STATE_TX_BITS) != 0;
}
_Static_assert(!(MT7975_CHAIN_STATE_TX_ONLY & ~MT7975_CHAIN_STATE_TX_BITS),
	       "the guard keeps every bit only the MT7975's transmit template has out of its chain-state words");

/* An A-die transaction (register reg, a read or a write of `value`) on a die that is off on this
 * board: our WM's radio state word `state` has the die's RADIO_STATE_OFF (radio_cmd.h; never on a
 * 677 board, and on no board before its bring-up has identified it). Of such a die only the TOP
 * sentinel and the chip ID are read: nothing written to it is known to be harmless, and the
 * MT7976's and MT7977's registers are not its. Where a bring-up of the W1701K's MT7975 was asked
 * (RADIO_STATE_MT7975) die 0 is judged by ctl_mt7975_denied instead, off or on. Judged as each
 * transaction starts (ctl.h ctl_adie), so every raw op that reaches the die is (SAR included), and
 * so is every RF program: the firmware's own never name a die that is off (radio/rfctl.c), and the
 * MT7975's TUNE reaches none of what ctl_mt7975_denied keeps. */
static int ctl_die_off_denied(uint32_t reg, int read, uint32_t value, uint32_t state)
{
	uint32_t die = HW_GET(MT7996_PROBE_CTL_AREG_DIE, reg), k = HW_GET(MT7996_PROBE_CTL_AREG_K, reg);
	uint32_t index = HW_GET(MT7996_PROBE_CTL_AREG_INDEX, reg);

	if (die >= ADIE_NUM_DIES)
		return 0;
	if (die == MT7975_DIE && (state & RADIO_STATE_MT7975))
		return ctl_mt7975_denied(k, index, read, value, !!(state & RADIO_STATE_OFF(die)));
	if (!(state & RADIO_STATE_OFF(die)))
		return 0;
	return !read || k != ADIE_K_TOP || (index != ADIE_TOP_SENTINEL && index != ADIE_TOP_CHIP_ID);
}

/* Whether a raw op {op, a, b, cc} of a host's program is one the guard keeps from it. */
static int ctl_denied(uint32_t op, uint32_t a, uint32_t b, uint32_t cc)
{
	switch (HW_GET(MT7996_PROBE_CTL_OP_CODE, op)) {
	case MT7996_PROBE_CTL_OP_W32:
		return ctl_mmio_denied(a, 1, b);
	case MT7996_PROBE_CTL_OP_RMW32:
		return ctl_mmio_denied(a, 1, cc);
	case MT7996_PROBE_CTL_OP_R32:
	case MT7996_PROBE_CTL_OP_POLL:
		return ctl_mmio_denied(a, 0, 0);
	case MT7996_PROBE_CTL_OP_AW:
		return ctl_adie_denied(a, 1, b, 1, b);
	case MT7996_PROBE_CTL_OP_ARMW:	/* what it leaves is not known here: taken as leaving `cc` alone */
		return ctl_adie_denied(a, 1, cc, 1, cc);
	case MT7996_PROBE_CTL_OP_AR:
	case MT7996_PROBE_CTL_OP_APOLL:
		return ctl_adie_denied(a, 0, 0, 0, 0);
	}
	return 0;	/* DELAY and END reach nothing; SAR is the synthesizer's search and reaches only it */
}

#endif
