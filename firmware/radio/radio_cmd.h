/* SPDX-License-Identifier: MIT */
/* Radio commands to our WM (the WM_RADIO_* block of wm/wm.h; host/w1700k/wm.py mirrors them).
 *
 *   SELFTEST                       -> RADIO_SELFTEST_MAGIC: the radio code runs (from CRAM)
 *   IDENTIFY                       the A-die chip IDs read and kept for the commands that follow
 *                                  (nothing comes back but the result and the state bit)
 *   BRINGUP [mt7975]               the cold bring-up: the ROM patch's radio init, the common and
 *                                  per-band PHY init, every die's RF init and calibrations;
 *                                  the EEPROM must be in WM_RADIO_EE first. mt7975 (0 if not
 *                                  given): on a 577 board, how far its die 0 is brought up
 *                                  (RADIO_MT7975_*); refused on any other board
 *   SETUP band lo lo_hi bwf        the band at an LO and a bandwidth (chanset.h chanset): everything
 *                                  the receive-only channel set writes, from the LO (Hz, [31:0] and
 *                                  [63:32]) and bwf = bandwidth [7:0] (0 20, 1 40, 2 80, 3 160,
 *                                  4 320 MHz: the sample rate) | chanset.h CHANSET_F_* [15:8] |
 *                                  RADIO_CHAN_NO_DCOC; the synthesizer by TUNE's program; then the
 *                                  RX DC-offset calibration. No channel numbers; the analog filter
 *                                  is not part of it (RF command FILTER)
 *   RATE band bw                   the band's bandwidth alone (chanset.h chanset_rate) at its
 *                                  current LO: no synthesizer, no DCOC; LO and filter stay. CAPTURE
 *                                  again afterwards
 *   DCOC band                      the RX DC-offset calibration at the band's current LO, filter
 *                                  and gain (after a SETUP)
 *   CAPTURE band bw                the band's capture path as MediaTek's capture prime leaves it
 *                                  (after its channel set; bw 0..4 as CHANSET)
 *   SELECT band                    ICAP listens to the band (no stream on another band running)
 *   STREAM packing [paths]         a stream with a packing schedule (RADIO_PACKING_*): the WA
 *                                  started if it packs, the route and ICAP0 armed, then the
 *                                  producer until the host's stop word; ACK when it has ended
 *                                  (RES = the producer's status, the result page as before), the
 *                                  route released. Refused at once (RADIO_STREAM_*, which are
 *                                  no producer status) unless the radio is up and the band
 *                                  ICAP listens to has its capture path set up: a stream of
 *                                  nothing never ends by itself, and a WA started before the
 *                                  radio is configured leaves it deaf for good. paths 2
 *                                  (RADIO_STREAM_PATHS_TWO; 0 or 1 is one path, as before):
 *                                  both of the band's capture paths, two sample times of each
 *                                  to a beat (iq_format.h "no packer"), so the stream is two
 *                                  coherent channels at the band's rate and costs what one
 *                                  costs at twice that rate. EXPERIMENTAL: the chunks do not
 *                                  say which they hold. Refused at the 320 MHz class, whose
 *                                  capture is another datapath
 *   STEP step arg                  one bring-up step alone, for development (RADIO_STEP_*)
 *
 * A band that is off on this board (RADIO_STATE_OFF: the W1701K's band 0, whose MT7975 our
 * firmware does not support) takes no command: SETUP, RATE, DCOC, CAPTURE, SELECT and the BAND,
 * RF_INIT and DCOC steps of it are RADIO_ERR_ARG, and BRINGUP passes over it.
 *
 * The W1701K's MT7975 (die 0, band 0) is left alone unless a bring-up is asked for it: BRINGUP's
 * argument, or the PATCH_INIT and XO_ID steps' (the identification keeps it until the next
 * load), a stage of RADIO_MT7975_*. Each stage adds MediaTek's receive-only steps of that die, in
 * MediaTek's order among the other dies' (hw/adie/mt7975.h), to what the stage before does:
 *   TOP    the patch init's: the AFE pulse, the TOP init, the trims; band 0 stays off
 *   INIT   band 0's per-band PHY init, die 0's RF init with its RC calibration, the PHY-init
 *          tail's FEM and E90 words; band 0 stays off
 *   ON     band 0 on: SETUP (the receive-only channel set and the MT7975's synthesizer, then its
 *          DCOC unless RADIO_CHAN_NO_DCOC), DCOC, RATE, CAPTURE, SELECT, STREAM, and of the RF
 *          commands all of them (FILTER, HOLD and REPHASE in the MT7975's own forms)
 * The state word then has RADIO_STATE_MT7975, and RADIO_STATE_OFF(0) below ON. With 0, every board
 * is brought up as before. EXPERIMENTAL, not run on a unit.
 */
#ifndef RADIO_RADIO_CMD_H
#define RADIO_RADIO_CMD_H

#define RADIO_OP_SELFTEST	1u
#define RADIO_OP_IDENTIFY	2u
#define RADIO_OP_BRINGUP	3u
#define RADIO_OP_SETUP		4u
#define RADIO_OP_STEP		5u
#define RADIO_OP_CAPTURE	6u
#define RADIO_OP_SELECT		7u
#define RADIO_OP_STREAM		8u
#define RADIO_OP_RATE		9u
#define RADIO_OP_DCOC		10u

#define RADIO_SELFTEST_MAGIC	0x52414449u	/* 'RADI' */

/* Packing schedules (stream/blob.py PACKINGS, in this order): which chunks go out packed to
 * 28 bits per sample pair (lossless, 8 KiB -> 7 KiB), or with SPLIT reduced to 14 bits per
 * sample pair and with SPLIT16 to 16 (iq_format.h, radio-reduced chunk), the others raw for the
 * SoC to reduce. */
#define RADIO_PACKING_RAW	0u	/* none: up to 160 Msps on one 10 GbE link */
#define RADIO_PACKING_HALF	1u	/* every other chunk (WM 7 + WA 9 of 32): 320 Msps on 10 GbE */
#define RADIO_PACKING_FULL	2u	/* every chunk (WM 16 + WA 16 of 32): up to 160 Msps, 7/8 of the bytes */
#define RADIO_PACKING_SPLIT	3u	/* 10 of 16 chunks reduced to 14 bits (of 32: WM 9 + WA 11), 6 of 16 raw for the SoC to reduce: 320 Msps on 5 Gbit/s */
#define RADIO_PACKING_SPLIT16	4u	/* 11 of 16 chunks reduced to 16 bits, 8 of I and of Q (of 32: WM 10 + WA 12), 5 of 16 raw for the SoC: 320 Msps in 5.2 Gbit/s */
#define RADIO_PACKINGS		5u
/* STREAM's results beside a producer's status (stream.h: those are below 0x100) */
#define RADIO_STREAM_NO_WA	0x100u		/* the WA did not start */
#define RADIO_STREAM_BAD_PACKING 0x200u		/* refused: not a packing schedule */
#define RADIO_STREAM_NOT_READY	0x300u		/* refused: the radio is not up, or no band is selected
						 * whose capture path is set up */
#define RADIO_STREAM_BAD_PATHS	0x400u		/* refused: not 0, 1 or 2 paths, or two at the 320 MHz class */
/* STREAM's second argument: how many of the band's capture paths a beat carries. */
#define RADIO_STREAM_PATHS_ONE	1u	/* path 0, four sample times to a beat (0 means this too) */
#define RADIO_STREAM_PATHS_TWO	2u	/* paths 0 and 1, two sample times of each to a beat */
/* The bandwidth class of SETUP, RATE and CAPTURE (0..4: 20, 40, 80, 160, 320 MHz) from which the
 * capture is the wide datapath. */
#define RADIO_BW_CLASS_320	4u

#define RADIO_CHAN_BW		0x000000ffu	/* SETUP arg 3 fields */
#define RADIO_CHAN_FLAGS	0x0000ff00u
#define RADIO_CHAN_NO_DCOC	0x00010000u

/* Results */
#define RADIO_OK		0u
#define RADIO_ERR_OP		1u	/* unknown op */
#define RADIO_ERR_ARG		2u	/* an argument out of range */
#define RADIO_ERR_ORDER		3u	/* a prerequisite has not run (RADIO_STATE_*) */
#define RADIO_ERR_HW		4u	/* a hardware access failed: see the failure record */

/* BRINGUP's argument, and PATCH_INIT's and XO_ID's: the MT7975 stage (above) */
#define RADIO_MT7975_NONE	0u
#define RADIO_MT7975_TOP	1u
#define RADIO_MT7975_INIT	2u
#define RADIO_MT7975_ON		3u

/* Development steps (RADIO_OP_STEP arg 0) */
#define RADIO_STEP_PATCH_INIT	1u	/* the ROM patch's radio init; arg 1 = the MT7975 stage */
#define RADIO_STEP_COMMON	2u	/* the common PHY init (before the bands) */
#define RADIO_STEP_BAND		3u	/* arg 1 = band: the per-band PHY init */
#define RADIO_STEP_RF_INIT	4u	/* arg 1 = die: RF init, R-cal, RC calibration */
#define RADIO_STEP_DCOC		5u	/* arg 1 = band: RX DC-offset calibration at its LO */
#define RADIO_STEP_POST		6u	/* the common init's tail (after the dies) */
#define RADIO_STEP_POOL		7u	/* the UMAC pool layout (the capture partition) */
#define RADIO_STEP_XO_ID	8u	/* the patch init's head alone: CBTOP and the XO, the chip IDs
					 * and the board identified (radio.h radio_bands), no A-die
					 * written; IDENTIFIED and the OFF bits, not PATCH_INIT; arg 1 =
					 * the MT7975 stage */

/* WM_RADIO_STATE bits */
#define RADIO_STATE_IDENTIFIED	(1u << 0)
#define RADIO_STATE_PATCH_INIT	(1u << 1)
#define RADIO_STATE_COMMON	(1u << 2)
#define RADIO_STATE_BAND(b)	(1u << (4 + (b)))	/* per-band PHY init done */
#define RADIO_STATE_RF(d)	(1u << (8 + (d)))	/* die d RF init and calibrations done */
#define RADIO_STATE_DCOC(d)	(1u << (12 + (d)))
#define RADIO_STATE_POST	(1u << 15)
#define RADIO_STATE_POOL	(1u << 3)
#define RADIO_STATE_UP		(1u << 16)	/* the whole bring-up */
/* Band b and its die are off on this board (radio.h radio_bands: the W1701K's band 0), set with
 * IDENTIFIED by the identification (PATCH_INIT, XO_ID); never on a 677 board. Every command that
 * takes the band refuses it with RADIO_ERR_ARG, and the guard (stream/guard.h) keeps raw programs
 * from the die but for the reads that identify it. */
#define RADIO_STATE_OFF(b)	(1u << (17 + (b)))
#define RADIO_STATE_OFF_ANY	(7u << 17)
#define RADIO_STATE_CHAN(b)	(1u << (20 + (b)))	/* band b is set up (SETUP) */
/* Die 0 is a 577 board's MT7975 and a bring-up was asked for it (RADIO_MT7975_*): set with
 * IDENTIFIED. The guard then judges die 0 by the MT7975's map (stream/guard.h). */
#define RADIO_STATE_MT7975	(1u << 23)
#define RADIO_STATE_CAPTURE(b)	(1u << (24 + (b)))	/* band b's capture path is set up */
#define RADIO_STATE_SELECTED(b)	(1u << (28 + (b)))	/* ICAP listens to band b (the last SELECT) */
#define RADIO_STATE_SELECTED_ANY	(7u << 28)

#endif
