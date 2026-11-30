/* SPDX-License-Identifier: MIT */
/* Our WM's mailbox, driven from the unit: radio commands (firmware/radio/radio_cmd.h), RF
 * commands and the control interpreter's programs (firmware/stream/ctl.h), over whatever reaches
 * the mailbox page. On a unit that is the driver's W1700K_SDR_CTL (device.c); in the tests, a
 * model of the WM (sniffer/tests/radio_check.c).
 */
#ifndef SNIFFER_RADIO_H
#define SNIFFER_RADIO_H

#include <stdint.h>

#define RADIO_EEPROM_BYTES 7680		/* of the unit's calibration image the WM takes */

struct radio_io {
	/* `n` word writes in order, then `n_read` words read from read_addr, all inside the
	 * mailbox page: as W1700K_SDR_CTL does it. 0, or a negative errno. */
	int (*ctl)(void *ctx, const uint32_t *addr, const uint32_t *val, int n, uint32_t read_addr,
		   uint32_t *read, int n_read);
	void (*nap)(void *ctx, int ms);
	void *ctx;
};

struct radio_err {
	char text[200];
};

struct radio_plan {
	uint64_t lo_hz;		/* band 0's LO */
	uint32_t bw;		/* its bandwidth class: 0, 1, 2 for 40, 80, 160 Msps */
	uint32_t filter_mhz;	/* its analog filter */
	int lna, lpf;		/* its gain: LNA 0..4 and LPF 0..9, or lna < 0 for the radio's own AGC */
};

/* Each returns 0, or -1 with the reason in err. */
int radio_status(const struct radio_io *io, uint32_t *words, struct radio_err *err);
int radio_wait_running(const struct radio_io *io, int timeout_ms, struct radio_err *err);
int radio_put_eeprom(const struct radio_io *io, const uint8_t *image, struct radio_err *err);
int radio_cmd(const struct radio_io *io, const char *name, uint32_t op, uint32_t a0, uint32_t a1, uint32_t a2,
	      uint32_t a3, int timeout_ms, struct radio_err *err);
int radio_gain(const struct radio_io *io, int lna, int lpf, struct radio_err *err);
/* The whole of it, from a WM that has just been downloaded to band 0 selected, set up and in
 * lock. eeprom: RADIO_EEPROM_BYTES. */
int radio_bring_up(const struct radio_io *io, const struct radio_plan *plan, const uint8_t *eeprom,
		   struct radio_err *err);

/* A command that is acknowledged only when what it started has ended (STREAM): post it, then ask.
 * radio_acked: 1 with its result once acknowledged, 0 not yet, -1 the WM is gone. */
int radio_post(const struct radio_io *io, uint32_t op, const uint32_t *args, uint32_t *req, struct radio_err *err);
int radio_acked(const struct radio_io *io, uint32_t req, uint32_t *res, struct radio_err *err);

/* One RF command: its result (0, or the firmware's code for "not in lock"), the result words in
 * outs (16 of them, may be NULL); -1 with the reason. */
int radio_rf(const struct radio_io *io, uint32_t command, uint32_t band, uint32_t b, uint32_t c,
	     uint32_t *outs, struct radio_err *err);

#endif
