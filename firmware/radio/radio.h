/* SPDX-License-Identifier: MIT */
/* The radio as our WM brings it up from cold: shared state of the radio modules.
 *
 * The host delivers the unit's EEPROM image (the calibration data MediaTek's driver sends with
 * EFUSE_CONTROL in buffer mode, 7,680 bytes) into radio_ee before the bring-up; every EEPROM
 * input of every module is read from it with ee8()/ee16(). radio_identify() reads the A-dies'
 * chip IDs and the D-die's revision once; the modules branch on them as MediaTek's firmware does.
 *
 * Modules (each with its own header): patch_init.h (the ROM patch's radio init), rfinit.h (A-die
 * RF init, R-cal, RC calibration), bandinit.h (the common PHY init and the per-band PHY init),
 * chanset.h (the receive-only channel set and the synthesizer), dcoc.h (RX DC-offset
 * calibration and its write-back). radio.c runs them in order.
 */
#ifndef RADIO_RADIO_H
#define RADIO_RADIO_H

#include <stdint.h>

#include "hw/adie/adie.h"
#include "hw/mt7996/conn.h"
#include "hal.h"
#include "radio_cmd.h"

#define RADIO_EE_BYTES		7680u	/* host/w1700k EEPROM_BYTES */
#define RADIO_DIES		ADIE_NUM_DIES
#define RADIO_BANDS		3u

extern uint8_t radio_ee[RADIO_EE_BYTES];

static inline uint32_t ee8(uint32_t off)
{
	return off < RADIO_EE_BYTES ? radio_ee[off] : 0;
}

static inline uint32_t ee16(uint32_t off)
{
	return ee8(off) | ee8(off + 1) << 8;
}

static inline uint32_t ee32(uint32_t off)
{
	return ee16(off) | ee16(off + 2) << 16;
}

struct radio_id {
	uint32_t chip_id[RADIO_DIES];	/* ADIE_TOP_CHIP_ID of each die */
	uint32_t hw_rev;		/* MT7996_CBTOP_HW_REV */
	uint32_t identified;
};
extern struct radio_id radio_id;

/* What the bring-up measured, for later commands: each die's RC-calibration code (adie.h
 * ADIE_RCTRIM; the MT7977's first code), valid where rc_valid has the die's bit (rfinit.c). */
struct radio_cal {
	uint32_t rc_code[RADIO_DIES];
	uint32_t rc_valid;
};
extern struct radio_cal radio_cal;

/* Each band's tuning as the commands left it: the LO (SETUP, TUNE) and the bandwidth class (SETUP,
 * RATE); set once SETUP has run. */
struct radio_band {
	uint64_t lo_hz;
	uint64_t lock_hz;	/* the LO its synthesizer last locked at (a TUNE's); 0: never. A HOLD moves
				 * lo_hz away from it and leaves it */
	uint32_t bw, set;
	/* The gain hold (phy.h MT7996_PHY_GAIN_HOLD_*): +0x8200's hold bits as the band's last channel
	 * set left them, which the AGC gets back; `held` while the hold bits are cleared. */
	uint32_t hold_8200, held;
};
extern struct radio_band radio_band[RADIO_BANDS];

/* Reads radio_id (once per bring-up, after the XO is up). */
static inline void radio_identify(void)
{
	for (uint32_t die = 0; die < RADIO_DIES; die++)
		radio_id.chip_id[die] = hal_ard(die, ADIE_K_TOP, ADIE_TOP_CHIP_ID);
	radio_id.hw_rev = hal_rd(MT7996_CBTOP_HW_REV);
	radio_id.identified = 1;
}

static inline int radio_is_mt7977(uint32_t die)
{
	return HW_GET(ADIE_TOP_CHIP_ID_PART, radio_id.chip_id[die]) == ADIE_TOP_CHIP_ID_PART_MT7977;
}

/* An MT7976 by its part number: what die 0 is on a 677 board. Never inferred from "not an
 * MT7977": the W1701K's die 0 is an MT7975. */
static inline int radio_is_mt7976(uint32_t die)
{
	return HW_GET(ADIE_TOP_CHIP_ID_PART, radio_id.chip_id[die]) == ADIE_TOP_CHIP_ID_PART_MT7976;
}

/* The bands this board's bring-up brings up: bit b for band b and its die b (ADIE_DIE_OF_BAND).
 * patch_init.c sets it once the board is identified (the strap, the XO up, the chip IDs read) and
 * keeps it until our WM is loaded again; 0 until then.
 *   677 (the W1700K, the XR1710G): RADIO_BANDS_ALL.
 *   577 (the W1701K): RADIO_BANDS_577. Its die 0 is an MT7975: unless a bring-up is asked for it
 *   (radio_mt7975 below) the identification reads its chip ID and nothing ever writes it, and
 *   band 0 takes no command; from RADIO_MT7975_ON, RADIO_BANDS_ALL.
 * Any other board is refused at the identification, before any A-die write. */
#define RADIO_BANDS_ALL		0x7u
#define RADIO_BANDS_577		0x6u
extern uint32_t radio_bands;

/* Band b, and with it die b, is off: the board has been identified and does not have it. Every
 * band and die loop of the bring-up passes it over, every command that takes a band refuses it,
 * and the guard keeps raw programs from its die (radio_cmd.h RADIO_STATE_OFF). Before the
 * identification no band is off: what was refused nowhere before is refused nowhere now, and on
 * a 677 board no band ever is. */
static inline int radio_band_off(uint32_t band)
{
	return radio_bands && !(radio_bands & 1u << band);
}

static inline int radio_die_off(uint32_t die)
{
	return radio_band_off(die);	/* die b serves band b */
}

/* An MT7975 by its part number: die 0 of the W1701K's 577 board. */
static inline int radio_is_mt7975(uint32_t die)
{
	return HW_GET(ADIE_TOP_CHIP_ID_PART, radio_id.chip_id[die]) == ADIE_TOP_CHIP_ID_PART_MT7975;
}

/* How far the bring-up of a 577 board's MT7975 (die 0, band 0) was asked to go: RADIO_MT7975_*
 * (radio_cmd.h), set by the identification from its argument and kept until our WM is loaded
 * again; RADIO_MT7975_NONE (0) on every other board, and on a 577 board that was not asked. Below
 * RADIO_MT7975_ON band 0 stays off (radio_band_off) for every command, and the stages' steps run
 * on die 0 through the two tests below. */
extern uint32_t radio_mt7975;

/* The patch init's steps of a die run on it: every die that is not off, and die 0 of a 577 board
 * from RADIO_MT7975_TOP. */
static inline int radio_die_patched(uint32_t die)
{
	return !radio_die_off(die) || (die == 0 && radio_mt7975 >= RADIO_MT7975_TOP);
}

/* The PHY init (common, per band, tail) and the RF init of band b and its die b run: every band
 * that is not off, and band 0 of a 577 board from RADIO_MT7975_INIT. */
static inline int radio_band_init(uint32_t band)
{
	return !radio_band_off(band) || (band == 0 && radio_mt7975 >= RADIO_MT7975_INIT);
}

/* MediaTek's ECO byte: die 2's chip ID [7:0]; it selects the RF_INIT variant of both MT7977 dies. */
static inline uint32_t radio_eco(void)
{
	return HW_GET(ADIE_TOP_CHIP_ID_VER, radio_id.chip_id[2]);
}

#endif
