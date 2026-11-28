/* SPDX-License-Identifier: MIT */
/*
 * MT7975 (die 0, band 0, the W1701K's 2.4 GHz receiver; mt7975.h) RX DC-offset calibration:
 * MediaTek's two calibration items as the stock WM runs them on this die, and the port's save list
 * (firmware/radio/dcoc.c). The MT7976's (hw/adie/dcoc.h, adie.h "RX DC-offset calibration") is
 * the model: the same two items, the same engine and codes, on this die's map.
 *
 * Sources: the W1701K's stock WM (build 20240726161530; WM addresses), decompiled and checked
 * against its listing [static, Ghidra]; decode, oracle and generator outside the repository
 * (research/mt7975-plan/dcoc: dcoc.md, dcoc_oracle.py, gen_dcoc.py). Die 0's power-on values
 * ("POR") from tests/data/mt7975/die0-por.txt [measured]. Run on the unit on 2026-11-27 (research
 * mt7975-plan/dcoc/results/dcoc-1.json) [measured]: on a cold die, BRINGUP at stage ON, SETUP at
 * 2437 MHz without its DCOC, then the DCOC command: result 0 in 10.5 ms; before it the 205 words
 * read as the decode has them; after it every saved register back, 0x1e4 / 0x1e8 0, and 23 of the
 * measured words changed (MT7975_DCOC_FINE_ROWS below, 0xbd4, 0xbe8), none at a rail.
 *
 * MediaTek's flow. Calibration mask bits 8 (fine) and 9 (coarse per gain step), table T1 entries
 * {0, 2, 4} and {1, 3, 5} (WM 0xe0031e5c), run by phyCalDo (WM 0xe00321fc) per chain WF 0..3,
 * through the per-type dispatchers WM 0xe004079c / 0xe00407c0 to this die's bodies (A-die type 5):
 *   fine (WM 0xe004e00c), on chain k = WF, P[0] = 0 (2.4 GHz), P[2] = 0 (the synthesizer in k 0,
 *   MT7975_K_SX, the one the channel set tunes):
 *     the chain under software control: MT7975_CHAIN_STATE_SW = MT7975_DCOC_SW_FINE (the
 *     MT7976's ADIE_CHAIN_EN_RX_DCOC), MT7975_CHAIN_STATE_OVR [31] = 1; MT7975_CHAIN_204 [10:9] =
 *     3; MT7975_CHAIN_160 [29] = 0; MT7975_DCOC_060 [15] = 1; MT7975_DCOC_SETUP2 [7:4] = 4; k 0
 *     MT7975_CHAIN_C38 [31:30] = 3; MT7975_CHAIN_950 [30:29] = 0; on chains but k 0,
 *     MT7975_CHAIN_STATE_SW [7:6] = 0;
 *     one coarse conversion: MT7975_DCOC_MODE = _COARSE, MT7975_DCOC_COARSE [23] = 1, the poll of
 *     MT7975_DCOC_DC_RB [15:13] == 0, two reads of it, [23] = 0, [21] = 1 and its two codes into
 *     [15:8] / [7:0] (the MT7976 keeps them for the fine step the same way);
 *     the fine engine: MT7975_DCOC_MODE = _FINE, the start codes, MT7975_DCOC_FINE [15] = 1,
 *     [27:26] = 2, [17] = 0, [31] = 1, MT7975_DCOC_FINE_WAIT_US, the poll of MT7975_DCOC_DONE
 *     [31:28] == 0, [31] = 0; MT7975_DCOC_MODE = _REST; MT7975_DCOC_COARSE [21] = 0; k 0
 *     MT7975_CHAIN_C38 [31:30] = 0;
 *   coarse per step (WM 0xe004e48e): the same head with MT7975_DCOC_SW_STEP (ADIE_CHAIN_EN_RX)
 *     and without the MT7975_DCOC_SETUP2 write; MT7975_DCOC_COARSE [21], [19:18], [17:16] = 0;
 *     MT7975_DCOC_STEP [31] = 1; MT7975_DCOC_214 [31:30] |= 3; per gain step 4..0
 *     (MT7975_DCOC_STEPS): MT7975_DCOC_STEP [30:27] = step, one coarse conversion (start, poll,
 *     stop); k 0 MT7975_CHAIN_C38 [31:30] = 0;
 *   each followed by the tail the MT7976's bodies have (phy_cal.h "Tail of every DCOC body"):
 *     the result read (WM 0xe0033b8c), WF_COMM +0xd4d0's lanes (WM 0xe003972c), this die's
 *     calibration-tail words (WM 0xe003930c, type 5: MT7975_CHAIN_1F0 [7:0] = 2, [23:16] = 5,
 *     MT7975_CHAIN_1F4 [23:16] = 0x0a, where the MT7976 writes 0x031 / 0x032), the D-die backup's
 *     restore and the band's WFSYS gate (WM 0xe00395d2), the calibration-end PHY pulse (WM
 *     0xe0039fa0), the A-die backup's restore (WM 0xe0038f00, 0xe0039096); then phyCalDo's
 *     write-back of the stored codes (WM 0xe0033ddc).
 * The polls are MediaTek's helper WM 0xe00361a6 with a 1 ms deadline: adie.h ADIE_DCOC_POLL_* (10
 * us, three satisfying reads 1 us apart, one deadline). POR: MT7975_DCOC_DC_RB 0x00001000,
 * MT7975_DCOC_DONE 0x04040000, both already at their done values [measured].
 * The block is the MT7976's at a 4-byte stride (research report 11.2.1): 0x922..0x929 ->
 * 0xad8..0xaf4 with its rest values; the readback / status words sit elsewhere (0x987 -> 0xbd4,
 * 0x98e -> 0xbe8) [static, matched body for body against the MT7976's WM 0xe004fb82 / 0xe0050074].
 *
 * Transmit. The chain-state words get MT7975_DCOC_SW_FINE / _SW_STEP (with [7:6] cleared on k 1..3:
 * 0x8003fb0b / 0x0003fb0b), MT7975_CHAIN_STATE_OVR = 0x80000000, then their saved values back
 * (0 / 0 at rest): no bit of MT7975_CHAIN_STATE_TX_BITS in any; MT7975_CHAIN_STATE_TX (0x1d8) is
 * never written; no TOP word is written by either body; nothing needs or enables a transmit block
 * or a loopback [static]. The fine body's 5 GHz branch (P[0] = 1: chain 0x070 [6], 0x160 [29] = 1)
 * and the second synthesizer's (P[2] = 1: k 3's 0xc38, 0x950 [30:29] = 3 on k 2 / 3) are not
 * ported: band 0 is 2.4 GHz, tuned by k 0.
 *
 * What the port leaves out of MediaTek's sequence, and why (all of it per chain and body):
 *   - the bit-3 backup and restore (calibration item 8 / 9, WM 0xe0032562 cases 8 and 9: the
 *     one-bank list WM 0xe006cb00 on k = WF, 50 words, the per-chain list 0xe006ca68 on k 0..3, 38
 *     words, the TOP list 0xe006ca44, 9 words; 426 D-die words and ARB_SCR x3): replaced, as on the
 *     other dies, by our save of what the bodies and the tail write (MT7975_DCOC_SAVE below: every
 *     entry is in MediaTek's lists and aligned), restored in MediaTek's restore order. MediaTek's
 *     lists also read and rewrite MT7976 word indices on this die: 0xa0f, 0x041, 0x042, 0x479 on
 *     every chain bank and 0x477 on k = WF (42 unaligned accesses per body); no body writes them,
 *     so the restore puts back only what the backup read, and leaving both out loses nothing.
 *   - the result read (WM 0xe0033b8c -> 0xe00357d6 / 0xe003583e, row tables WM 0xe005bf60 /
 *     0xe005bf24) and phyCalDo's write-back (WM 0xe0033ddc -> 0xe0035c64 ...): their table has no
 *     A-die type, so on this die they read and write the MT7976's result rows 0x8e0..0x8e2,
 *     0x8e6..0x8e8 (fine) and 0x8f0..0x8f2, 0x8f6..0x8f8 (coarse), eight of each twelve unaligned,
 *     the aligned four (0 at POR) of no known role here. Left out: no row of this die is read,
 *     checked or rewritten by MediaTek's indices, and the codes stay where the engine leaves them
 *     (dcoc.c's model on every die). Where that is on the MT7975 was found on the unit: the fine
 *     item's rows are the MT7976's at 0x9a0 + 4 (i - 0x8e0) (MT7975_DCOC_FINE_ROWS below), and
 *     the port reads and checks them there in place of MediaTek's result read. The coarse per-step
 *     item's codes are in none of the words read (the MT7976's rows at the same stride, 0x9e0..,
 *     kept their power-on values), so nothing of it is checked; 0xbd4 holds its last conversion's.
 *   - the synthesizer retune before each body (item 10: the channel set tuned it), phyCalDo's op
 *     0x10 (WM 0xe0036516: D-die words of the chain cleared) and bookkeeping, the log gate WM
 *     0xe0038ad0 (D-die reads only): as on the other dies.
 *
 * Confidence tags: [measured], [static], [inferred], [not run on a unit].
 */
#ifndef HW_ADIE_MT7975_DCOC_H
#define HW_ADIE_MT7975_DCOC_H

#include "../hw_bits.h"
#include "adie.h"
#include "dcoc.h"
#include "mt7975.h"
#include "rfmodes.h"

/* ------------------------------------------------------------------------
 * The fine item's result rows on this die: the MT7976's (adie.h ADIE_DCOC_FI* / ADIE_DCOC_FQ*)
 * at MT7975_DCOC_ROW(i), with their fields, in MediaTek's row order (hw/adie/dcoc.h
 * ADIE_DCOC_FINE_ROWS). On the unit after the DCOC [measured 2026-11-27]: k 0 0x9a4 0x44434443,
 * 0x9a8 0x48000000, 0x9bc 0x3c3d3c3d, 0x9c0 0x3a000000; k 1 0x373a383a, 0x32000000, 0x43424342,
 * 0x46000000; k 2, k 3 alike, every code within 0x32..0x48; 0x9a0 and 0x9b8 (slot 0) kept 0x40,
 * their power-on code. POR 0x40404040 / 0x40000000. Range MediaTek's for the MT7976 (ADIE_DCOC_F_MIN
 * .. _MAX), which these codes sit well inside. The codes survive a firmware reload, BRINGUP and a
 * SETUP without the DCOC on a die that is not power-cycled (RF init does not reset them) [measured]:
 * a warm die keeps its last DCOC. Out of range, dcoc.c records it in dcoc_fail and writes nothing:
 * MediaTek's write-back of defaults on this die goes to the MT7976's indices.
 * ------------------------------------------------------------------------ */
#define MT7975_DCOC_ROW(i)              (0x9a0u + 4u * ((i) - ADIE_DCOC_FI0))
#define MT7975_DCOC_FINE_ROWS(X) \
	X(MT7975_DCOC_ROW(ADIE_DCOC_FI2), ADIE_DCOC_F_SLOT5) \
	X(MT7975_DCOC_ROW(ADIE_DCOC_FQ2), ADIE_DCOC_F_SLOT5) \
	X(MT7975_DCOC_ROW(ADIE_DCOC_FI1), ADIE_DCOC_F_SLOTS1_4) \
	X(MT7975_DCOC_ROW(ADIE_DCOC_FQ1), ADIE_DCOC_F_SLOTS1_4) \
	X(MT7975_DCOC_ROW(ADIE_DCOC_FI0), ADIE_DCOC_F_SLOT0) \
	X(MT7975_DCOC_ROW(ADIE_DCOC_FQ0), ADIE_DCOC_F_SLOT0)

/* ------------------------------------------------------------------------
 * The head of both bodies. Chain bank k = WF unless noted. [static]
 * ------------------------------------------------------------------------ */
/* MT7975_CHAIN_STATE_SW (0x1e4), a whole word: the MT7976's ADIE_CHAIN_EN states. On every chain
 * but k 0 (MediaTek: WF != 0, with P[2] = 0) [7:6] of it are then cleared (two of the standby
 * base bits, rfmodes.h). POR 0. */
#define MT7975_DCOC_SW_FINE             ADIE_CHAIN_EN_RX_DCOC	/* 0x8003fbcb */
#define MT7975_DCOC_SW_STEP             ADIE_CHAIN_EN_RX	/* 0x0003fbcb */
#define MT7975_DCOC_SW_LO               HW_GENMASK(7, 6)
/* MT7975_CHAIN_STATE_OVR (0x1e8): [31] set (a read-modify-write), the MT7976's 0x011 = 0x80000000.
 * POR 0. */
#define MT7975_DCOC_OVR_SW              HW_BIT(31)
/* MT7975_CHAIN_204: [10:9] set where the MT7976 sets ADIE_CHAIN_CTL_ON (0x001 [9:8]). */
#define MT7975_DCOC_204_ON              HW_GENMASK(10, 9)
/* MT7975_CHAIN_160 [29] (MT7975_160_SX) cleared: 2.4 GHz. */
/* 0x060 of the chain bank (not TOP 0x060): [15] set on 2.4 GHz (5 GHz: chain 0x070 [6]). POR
 * 0x55071000; 0x750f08b0 after RF init. Role unknown. */
#define MT7975_DCOC_060                 0x060u
#define   MT7975_DCOC_060_2G4           HW_BIT(15)
/* 0xae4: the MT7977's fine-cal setup ADIE_DCOC_SETUP2 (0x925) at the block's stride; the fine
 * body sets [7:4] = 4 on 2.4 GHz (else [23:20] = 4). POR 0x40420040: already 4. */
#define MT7975_DCOC_SETUP2              0xae4u
#define   MT7975_DCOC_SETUP2_G0         HW_GENMASK(7, 4)
#define   MT7975_DCOC_SETUP2_G0_VAL     4u
/* k 0 (MT7975_K_SX) MT7975_CHAIN_C38 [31:30] = 3 around each body, 0 after: where the MT7976
 * forces its SX output (ADIE_SX_OUT_FORCE, 0xa0f [1:0] = 3, on its SX bank). */
#define MT7975_DCOC_C38_SX              3u
/* MT7975_CHAIN_950 [30:29] (MT7975_950_F30_29) cleared: SX 0 (the 2.4 GHz tune clears it on k 2 /
 * 3 too). */

/* ------------------------------------------------------------------------
 * The DC engine: the MT7976's block (adie.h 0x922..0x929) at a 4-byte stride, plus its mode and
 * status words. [static][measured POR]
 * ------------------------------------------------------------------------ */
/* 0x09c: the engine's mode, the place of the MT7976's 0x607 (MT7976_DCOC_607): whole words,
 * _COARSE for the coarse conversion, _FINE for the fine engine, _REST after (its POR value). */
#define MT7975_DCOC_MODE                0x09cu
#define   MT7975_DCOC_MODE_COARSE       0x0000c282u
#define   MT7975_DCOC_MODE_FINE         0x0000c482u
#define   MT7975_DCOC_MODE_REST         0x0000c082u
/* 0xadc: ADIE_DCOC_COARSE (0x923), the same fields. POR 0x00030000 (the MT7976's rest value). */
#define MT7975_DCOC_COARSE              0xadcu
#define   MT7975_DCOC_COARSE_START      HW_BIT(23)
#define   MT7975_DCOC_COARSE_APPLY      HW_BIT(21)
#define   MT7975_DCOC_COARSE_1918       HW_GENMASK(19, 18)
#define   MT7975_DCOC_COARSE_1716       HW_GENMASK(17, 16)
#define   MT7975_DCOC_COARSE_CODE_B     HW_GENMASK(15, 8)
#define   MT7975_DCOC_COARSE_CODE_A     HW_GENMASK(7, 0)
/* 0xbd4: the coarse conversion's readback, ADIE_DCOC_DC_RB's (0x987) fields: polled [15:13] == 0,
 * then read twice: code A from the first read's [31:24], code B from the second's [23:16]. RO.
 * POR 0x00001000. */
#define MT7975_DCOC_DC_RB               0xbd4u
#define   MT7975_DCOC_DC_RB_CODE_A      HW_GENMASK(31, 24)
#define   MT7975_DCOC_DC_RB_CODE_B      HW_GENMASK(23, 16)
#define   MT7975_DCOC_DC_RB_BUSY        HW_GENMASK(15, 13)
/* 0xad8: ADIE_DCOC_FINE (0x922): [15] = 1, [27:26] = 2, [17] = 0, then [31] = 1 (the MT7976 sets
 * [15] in its TX loop-DC mode only). POR 0. */
#define MT7975_DCOC_FINE                0xad8u
#define   MT7975_DCOC_FINE_START        HW_BIT(31)
#define   MT7975_DCOC_FINE_MODE         HW_GENMASK(27, 26)
#define   MT7975_DCOC_FINE_MODE_DC      2u
#define   MT7975_DCOC_FINE_B17          HW_BIT(17)
#define   MT7975_DCOC_FINE_B15          HW_BIT(15)
/* 0xaec / 0xaf0 / 0xaf4: the fine engine's start codes (0x927 / 0x928 / 0x929), 0x18 per byte;
 * POR 0x09 per byte, the MT7976's rest value. */
#define MT7975_DCOC_START0              0xaecu
#define MT7975_DCOC_START1              0xaf0u
#define MT7975_DCOC_START2              0xaf4u
#define   MT7975_DCOC_START_CODES       ADIE_DCOC_START_CODES	/* 0x18181818 */
#define   MT7975_DCOC_START_CODE        ADIE_DCOC_START_CODE	/* 0x18 */
/* 0xbe8: the fine engine's status: polled [31:28] == 0 after MT7975_DCOC_FINE_WAIT_US (the ROM
 * delay WM 0xe004e314, 0x5dc), where the MT7976 polls 0x98e [15] == 1 (its [31:28] is the gain
 * step counter while the engine runs). RO. POR 0x04040000. */
#define MT7975_DCOC_DONE                0xbe8u
#define   MT7975_DCOC_DONE_STEP         HW_GENMASK(31, 28)
#define MT7975_DCOC_FINE_WAIT_US        1500u

/* ------------------------------------------------------------------------
 * The coarse per-step body's words. [static][measured POR]
 * ------------------------------------------------------------------------ */
/* 0x768: the RX step override, the MT7976's ADIE_DCOC_STEP (0x600: [16] enable, [11:8] the LNA
 * index): [31] = 1, then [30:27] = the step before each conversion. POR 0. */
#define MT7975_DCOC_STEP                0x768u
#define   MT7975_DCOC_STEP_EN           HW_BIT(31)
#define   MT7975_DCOC_STEP_IDX          HW_GENMASK(30, 27)
#define MT7975_DCOC_STEPS               { 4u, 3u, 2u, 1u, 0u }	/* the body's stack word 0x01020304, then 0 */
/* 0x214: [31:30] |= 3, the MT7976's ADIE_DCOC_024 [31:30] (_MODE_STEP); POR 0x00000044, that
 * word's rest value. */
#define MT7975_DCOC_214                 0x214u
#define   MT7975_DCOC_214_MODE          HW_GENMASK(31, 30)

/* ------------------------------------------------------------------------
 * The calibration-tail words (WM 0xe003930c, type 5): MT7975_CHAIN_1F0 [7:0] = 2, [23:16] = 5,
 * then MT7975_CHAIN_1F4 [23:16] = 0x0a, each a read-modify-write; restored after. 0x1f0 / 0x1f4
 * are the MT7976's ADIE_CALTAIL_031 / _032 (the per-band TOP init leaves 0x00105008 / 0, the
 * MT7976's rest values). [static]
 * ------------------------------------------------------------------------ */
#define MT7975_DCOC_TAIL_LO             HW_GENMASK(7, 0)
#define MT7975_DCOC_TAIL_HI             HW_GENMASK(23, 16)
#define   MT7975_DCOC_TAIL_1F0_LO       2u
#define   MT7975_DCOC_TAIL_1F0_HI       5u
#define   MT7975_DCOC_TAIL_1F4_HI       0x0au

/* ------------------------------------------------------------------------
 * Save list (dcoc.c): every register the two bodies and their tail write, X(role, index), role
 * ADIE_DCOC_W the calibrated chain (k = WF), ADIE_DCOC_S the synthesizer's bank (MT7975_K_SX, k
 * 0), in MediaTek's restore order (WM 0xe0038f00: the one-bank list on k = WF, then the per-chain
 * list on k 0..3), each at its first write there. All aligned, all on k 0..3; no TOP word. Every
 * value written back is the one read from the same register by the save. [static]
 * ------------------------------------------------------------------------ */
/* BEGIN GENERATED (research/mt7975-plan/dcoc/gen_dcoc.py from the WM's lists 0xe006cb00 / 0xe006ca68 and
 * the bodies 0xe004e00c / 0xe004e48e; do not edit) */

/* chain WF 1..3 (WF != MT7975_K_SX): 18 registers. [static] */
#define MT7975_DCOC_SAVE(X) \
	X(ADIE_DCOC_W, MT7975_CHAIN_1F0) \
	X(ADIE_DCOC_W, MT7975_CHAIN_1F4) \
	X(ADIE_DCOC_W, MT7975_CHAIN_STATE_OVR) \
	X(ADIE_DCOC_W, MT7975_CHAIN_STATE_SW) \
	X(ADIE_DCOC_W, MT7975_CHAIN_204) \
	X(ADIE_DCOC_W, MT7975_CHAIN_160) \
	X(ADIE_DCOC_W, MT7975_DCOC_214) \
	X(ADIE_DCOC_W, MT7975_DCOC_STEP) \
	X(ADIE_DCOC_W, MT7975_DCOC_060) \
	X(ADIE_DCOC_W, MT7975_CHAIN_950) \
	X(ADIE_DCOC_W, MT7975_DCOC_COARSE) \
	X(ADIE_DCOC_W, MT7975_DCOC_MODE) \
	X(ADIE_DCOC_W, MT7975_DCOC_FINE) \
	X(ADIE_DCOC_W, MT7975_DCOC_SETUP2) \
	X(ADIE_DCOC_W, MT7975_DCOC_START0) \
	X(ADIE_DCOC_W, MT7975_DCOC_START1) \
	X(ADIE_DCOC_W, MT7975_DCOC_START2) \
	X(ADIE_DCOC_S, MT7975_CHAIN_C38)

/* chain WF = MT7975_K_SX (k 0): the SX bank is the chain: 18 registers. [static] */
#define MT7975_DCOC_SAVE_SX(X) \
	X(ADIE_DCOC_W, MT7975_CHAIN_1F0) \
	X(ADIE_DCOC_W, MT7975_CHAIN_1F4) \
	X(ADIE_DCOC_W, MT7975_CHAIN_STATE_OVR) \
	X(ADIE_DCOC_W, MT7975_CHAIN_STATE_SW) \
	X(ADIE_DCOC_W, MT7975_CHAIN_204) \
	X(ADIE_DCOC_W, MT7975_CHAIN_160) \
	X(ADIE_DCOC_W, MT7975_DCOC_214) \
	X(ADIE_DCOC_W, MT7975_DCOC_STEP) \
	X(ADIE_DCOC_W, MT7975_DCOC_060) \
	X(ADIE_DCOC_W, MT7975_CHAIN_C38) \
	X(ADIE_DCOC_W, MT7975_CHAIN_950) \
	X(ADIE_DCOC_W, MT7975_DCOC_COARSE) \
	X(ADIE_DCOC_W, MT7975_DCOC_MODE) \
	X(ADIE_DCOC_W, MT7975_DCOC_FINE) \
	X(ADIE_DCOC_W, MT7975_DCOC_SETUP2) \
	X(ADIE_DCOC_W, MT7975_DCOC_START0) \
	X(ADIE_DCOC_W, MT7975_DCOC_START1) \
	X(ADIE_DCOC_W, MT7975_DCOC_START2)

/* END GENERATED */

#endif /* HW_ADIE_MT7975_DCOC_H */
