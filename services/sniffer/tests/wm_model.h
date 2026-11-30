/* SPDX-License-Identifier: MIT */
/* Our WM's mailbox page as a program sees it through the driver's control call: a model, for
 * the tests of what talks to it (radio_check.c: radio.c alone; fake_device.c: the daemon whole).
 * It answers a radio command and a control program at the step after the one that posted it,
 * as a WM between two polls does. What it is asked to do goes to `wm_out`, a line each.
 */
#ifndef SNIFFER_TESTS_WM_MODEL_H
#define SNIFFER_TESTS_WM_MODEL_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hw/mt7996/probe_page.h"
#include "radio.h"
#include "radio/radio_cmd.h"
#include "wm/wm.h"

#define PAGE 0x0090b000u
#define PAGE_WORDS 0x1400u
#define EE_BASE 0xe0123400u

static uint32_t page[PAGE_WORDS], ee[RADIO_EEPROM_BYTES / 4];
static const char *mode = "";
static int fail_op = -1, calls;
static uint32_t seen;
static FILE *wm_out;		/* where its lines go; NULL: nowhere */

static uint32_t *at(uint32_t addr)
{
	if (addr < PAGE || addr >= PAGE + 4 * PAGE_WORDS || addr & 3) {
		fprintf(wm_out ? wm_out : stderr, "out of the page: %#x\n", addr);
		exit(3);
	}
	return &page[(addr - PAGE) / 4];
}

/* What our WM does between two looks at its mailbox. */
static void wm_step(void)
{
	uint32_t *st = at(WM_STATUS);

	st[WM_BEATS_AT / 4]++;
	if (!strcmp(mode, "trap") && calls > 40) {
		st[WM_STATE_AT / 4] = WM_STATE_TRAPPED;
		st[WM_TRAP_CAUSE / 4] = 5;
		return;
	}
	if (st[WM_RADIO_REQ / 4] != st[WM_RADIO_ACK / 4] && st[WM_RADIO_REQ / 4] != seen) {
		uint32_t op = st[WM_RADIO_OP / 4], *a = &st[WM_RADIO_ARG(0) / 4];

		seen = st[WM_RADIO_REQ / 4];	/* a stream stays unacknowledged while it runs */

		if (wm_out)
			fprintf(wm_out, "radio %u %u %u %u %u\n", op, a[0], a[1], a[2], a[3]);
		st[WM_RADIO_RES / 4] = (int)op == fail_op ? RADIO_ERR_HW : RADIO_OK;
		st[WM_RADIO_FAIL_CODE / 4] = (int)op == fail_op ? 1 : 0;
		st[WM_RADIO_FAIL_ARG / 4] = (int)op == fail_op ? 0x820e3000u : 0;
		if (op != RADIO_OP_STREAM)
			st[WM_RADIO_ACK / 4] = st[WM_RADIO_REQ / 4];
	}
	if (*at(MT7996_PROBE_CTL_REQ) != *at(MT7996_PROBE_CTL_ACK)) {
		uint32_t n = *at(MT7996_PROBE_CTL_COUNT), status = 0;

		for (uint32_t k = 0; k < n && !status; k++) {
			uint32_t *op = at(MT7996_PROBE_CTL_OP(k)), code = op[0] & 0xffu;

			if (code == MT7996_PROBE_CTL_OP_W32 && op[1] >= EE_BASE && op[1] < EE_BASE + RADIO_EEPROM_BYTES) {
				ee[(op[1] - EE_BASE) / 4] = op[2];
			} else if (code == MT7996_PROBE_CTL_OP_R32 && op[1] >= EE_BASE && op[1] < EE_BASE + RADIO_EEPROM_BYTES) {
				*at(MT7996_PROBE_CTL_RES(k)) = ee[(op[1] - EE_BASE) / 4];
			} else if (code == MT7996_PROBE_CTL_OP_RF) {
				if (wm_out)
					fprintf(wm_out, "rf %u band %u %u %u\n", op[1] & 0xffu, op[1] >> 8, op[2], op[3]);
				*at(MT7996_PROBE_CTL_RES(k)) = 0;
				*at(MT7996_PROBE_CTL_RF_OUTS) = 3;
				*at(MT7996_PROBE_CTL_RF_OUT(0)) = !strcmp(mode, "unlocked") ? 1 : 0;
			} else {
				status = k << 8 | 1;	/* bad op */
			}
		}
		*at(MT7996_PROBE_CTL_STATUS) = status;
		*at(MT7996_PROBE_CTL_ACK) = *at(MT7996_PROBE_CTL_REQ);
	}
}

/* The WM as it is once its firmware has been loaded and it runs. */
static void wm_boot(void)
{
	uint32_t *st;

	memset(page, 0, sizeof(page));
	seen = 0;
	st = at(WM_STATUS);
	st[WM_MAGIC_AT / 4] = WM_MAGIC;
	st[WM_VERSION_AT / 4] = WM_VERSION;
	st[WM_STATE_AT / 4] = WM_STATE_RUNNING;
	st[WM_RADIO_EE / 4] = EE_BASE;
}

#endif
