/* SPDX-License-Identifier: MIT */
/* The ROM patch's radio init (MediaTek MCU_Patch_init), run by our WM first at bring-up. */
#ifndef RADIO_PATCH_INIT_H
#define RADIO_PATCH_INIT_H

#include <stdint.h>

#include "radio_cmd.h"

/* RADIO_OK, or RADIO_ERR_HW (an unsupported A-die combination or chip, a failed access). Sets
 * radio_bands (radio.h) once the board is identified. */
uint32_t patch_init(void);

/* Its head alone (RADIO_STEP_XO_ID): CBTOP and the XO, the chip IDs, and the board identified
 * (radio_bands), with no A-die written. RADIO_OK, or RADIO_ERR_HW as patch_init(). */
uint32_t patch_identify(void);

#endif
