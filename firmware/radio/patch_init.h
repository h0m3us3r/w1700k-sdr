/* SPDX-License-Identifier: MIT */
/* The ROM patch's radio init (MediaTek MCU_Patch_init), run by our WM first at bring-up. */
#ifndef RADIO_PATCH_INIT_H
#define RADIO_PATCH_INIT_H

#include <stdint.h>

#include "radio_cmd.h"

/* RADIO_OK, or RADIO_ERR_HW (an unsupported A-die combination or chip, a failed access, or an
 * MT7975 stage asked of a board that is no 577 one). Sets radio_bands and radio_mt7975 (radio.h)
 * once the board is identified; mt7975: RADIO_MT7975_* (radio_cmd.h), 0 for none. */
uint32_t patch_init(uint32_t mt7975);

/* Its head alone (RADIO_STEP_XO_ID): CBTOP and the XO, the chip IDs, and the board identified
 * (radio_bands, radio_mt7975), with no A-die written. RADIO_OK, or RADIO_ERR_HW as patch_init(). */
uint32_t patch_identify(uint32_t mt7975);

#endif
