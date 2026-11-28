/* SPDX-License-Identifier: MIT */
/*
 * MT7975 A-die: die 0, band 0, the 2.4 GHz receiver of the W1701K's "577" board (adie.h
 * ADIE_CHIP_ID_MT7975, 0x79758a02 at TOP 0x02c). MediaTek's AdieSel type 5
 * (phy_map.h MT7996_PHY_ADIESEL_MT7975).
 *
 * Sources: the unit's stock ROM patch (build 20240726161535a) and WM (20240726161530),
 * disassembled [static]; die 0 read on the unit with our firmware loaded and no bring-up step,
 * every aligned register of k 0..3 and TOP but TOP 0x200..0x2ff, twice, in two loads, the same
 * values both times (2026-11-25): its power-on state, "POR" below [measured]. Since
 * then every stage of the bring-up has run on that unit and its registers were read back against
 * the decodes (2026-11-26: 935 of 937 after INIT, 969 of 972 after ON, the differences explained
 * below and in docs/boards/w1701k.md); a part still marked [not run on a unit] below says so of
 * itself.
 *
 * ADDRESS SPACE. Like the MT7976 and MT7977 a 12-bit register index per bank (adie.h), but byte
 * addressed: every index MediaTek's MT7975 receive code and tables name (about 250) is a multiple
 * of 4 (the exception: the type-5 save / restore lists of calibration items 8 and 9, WM 0xe006ca68
 * and 0xe006cb00, read and rewrite 0xa0f, 0x041, 0x042, 0x477 and 0x479 of die 0's chain banks,
 * MT7976 word indices [static, Ghidra]; our port never touches them and the guard refuses them),
 * and the census found dense runs of non-zero words at a stride of 4 (97 in a row at
 * 0x380..0x500 of k 0) and an ID word, 0x00007975, at 0xffc of every chain bank [static][measured].
 * So the same number means another register here than on the MT7976: an MT7976 program, table or
 * index list must never be sent to this die. Several MT7976 blocks reappear at a 4-byte stride
 * with their rest values (the strobe word, the DCOC block 0x922..0x929 at 0xad8..0xaf4, the RC
 * calibration words; research report section 11.2.1) [measured]; the common TOP block (0x000,
 * 0x00c, 0x02c, 0x034, 0x038, 0x060, 0x068, 0x070) sits at the MT7976/MT7977 indices with their
 * values, and adie.h's names are used for it here [measured].
 * Banks: k 0..3 the four chains, k 0 also the master synthesizer (MediaTek programs the
 * synthesizer in k 0 and only the LO distribution in k 1..3) [static]; k 15 TOP. There is no
 * k 4: MediaTek's per-chain loops stop at 4 banks for this die (WM 0xe0038b84) [static].
 * Chains 0 and 3 differ from 1 and 2 in seven POR words (0x190, 0x1a8, 0xbdc, 0xd70 [1], 0xd90
 * [1], 0xda8 [16], 0xd7c [20:16]) that no MediaTek code writes [measured]. Six of them are fixed:
 * the same in eight reads on a power-cycled unit before any bring-up step as in the first dump. The
 * seventh is live there: 0xd7c [20:16] of chains 0 and 3 read 0x01 to 0x1d, rising from one read to
 * the next (chains 1 and 2: 0x40000000 every time) [measured 2026-11-28].
 *
 * HAZARD: never read an index that is not a multiple of 4 (what it decodes to is unknown), never
 * a bank k 4 or above (the die has none; on other dies k 5..14 alias k 0 and raw chip-selects
 * blank a die), and never TOP 0x200..0x2ff (adie.h HAZARDS: a read there wedged another die's
 * reads until a power cycle). TOP 0x2c4 and 0x2c8 are written by MediaTek's TOP init with the
 * values below and by nothing else: write them with those values only. [static][measured]
 *
 * TRANSMIT. The chain-state words hold the per-mode block-enable templates of rfmodes.h's
 * encoding: at POR 0x1d4 = 0x000023c1 (ADIE_CHAIN_EN_STANDBY), 0x1d8 = 0x01e823c5 (the transmit
 * template: ADIE_CHAIN_EN_TX without bit 20), 0x1dc = 0x1e0 = 0x0003fbcb (ADIE_CHAIN_EN_RX), 0x1e4
 * = 0x1e8 = 0 (the software state and override, like the MT7976's 0x010 / 0x011 at rest)
 * [measured]. RF init writes three templates on every chain as MediaTek does at every boot: 0x1d4
 * = 0x001023c5, 0x1d8 = 0x01f823c5, 0x1dc = 0x0013fbcb [static tables, measured]. A transmit
 * template exists from power-on, and writing it creates no transmit state that was not there.
 * 0x250 is no template: it reads the state in force (MT7975_CHAIN_STATE_NOW below). What selects
 * a template is the D-die's TX / RX control [inferred]; our firmware keeps the MAC's transmit
 * disabled and runs no transmit calibration. Of ours only REPHASE and the DCOC write 0x1e4 /
 * 0x1e8, with MediaTek's receive values and 0 ("A chain under software control" below). The guard
 * keeps a host's raw program, and every RF program, from 0x1d8 and from the MT7976's transmit and
 * detector bits in the others (stream/guard.h ctl_mt7975_denied; MT7975_CHAIN_STATE_TX_BITS).
 *
 * Confidence tags: [measured], [static], [inferred], [not run on a unit].
 */
#ifndef HW_MT7975_ADIE_H
#define HW_MT7975_ADIE_H

#include "../hw_bits.h"
#include "adie.h"
#include "rfmodes.h"

#define MT7975_DIE                      0u
#define MT7975_NUM_CHAINS               4u	/* k 0..3; no k 4 */
/* The synthesizer MediaTek's channel set tunes; its DC calibrations use k 3 as a second
 * synthesizer path's bank (their P[2], "SX" in the log format at WM 0xe005998c) [static, Ghidra]. */
#define MT7975_K_SX                     0u
#define MT7975_INDEX_ALIGN              4u	/* every register index is a multiple of 4 */
#define MT7975_CHAIN_ID                 0xffcu	/* every chain bank: 0x00007975 [measured] */
#define   MT7975_CHAIN_ID_VAL           0x00007975u

/* ------------------------------------------------------------------------
 * The ROM patch's TOP init (MediaTek MCU_Patch_init step 12, the MT7975 routine patch 0x9012c2,
 * reached from the chip-ID switch at patch 0x90172a). 18 whole-word writes; ADIE_TOP_A00 first
 * (adie.h ADIE_TOP_A00_INIT), then ADIE_TOP_A00_SETTLE_US (ROM delay at patch 0x009012dc), then
 * these in this order. No read, no read-modify-write. mt76's MT7986 "patch_7975" writes 17 of the
 * 18 alike. POR -> MediaTek's value [measured POR, static values]: the four 0x348-family words
 * 0x114 -> 2, the four 0x344-family words 8 -> 0x88, 0xa1c 0x30000a88 -> 0x30000aaa, 0xa84
 * 0x8470008a (already), 0xa88 0x7878aaaa -> 0x3900aaaa, 0x074 0xffff0000 -> 2, 0xaa4 0x00001fe0 ->
 * 0x01001fc0, 0x070 0 -> 5, 0xa80 0x44d47000 -> 0x44d07000; 0x2c4 / 0x2c8 never read.
 * TOP holds four identical per-chain blocks of 12 words at a stride of 0x30 (0x320, 0x350, 0x380,
 * 0x3b0); the 0x344 / 0x348 writes land on +0x24 / +0x28 of each [measured].
 * Names after mt76's MT7986 regs.h where it has one (COCLK, XO_2, XO_CTRL6); the rest are
 * offset names, roles unknown.
 * ------------------------------------------------------------------------ */
#define MT7975_TOP_CHBLK(n)             (0x320u + 0x30u * (n))	/* n 0..3 */
#define MT7975_TOP_CHBLK_24(n)          (MT7975_TOP_CHBLK(n) + 0x24u)	/* 0x344 0x374 0x3a4 0x3d4 */
#define   MT7975_TOP_CHBLK_24_INIT      0x00000088u
#define MT7975_TOP_CHBLK_28(n)          (MT7975_TOP_CHBLK(n) + 0x28u)	/* 0x348 0x378 0x3a8 0x3d8 */
#define   MT7975_TOP_CHBLK_28_INIT      0x00000002u
#define MT7975_TOP_COCLK                0xa1cu
#define   MT7975_TOP_COCLK_INIT         0x30000aaau
#define   MT7975_TOP_COCLK_FEM          HW_BIT(1)	/* the PHY-init tail's FEM word (below) */
#define MT7975_TOP_XO2                  0xa84u
#define   MT7975_TOP_XO2_INIT           0x8470008au
#define MT7975_TOP_A88                  0xa88u
#define   MT7975_TOP_A88_INIT           0x3900aaaau
#define   MT7975_TOP_A88_SX_LO          HW_GENMASK(1, 0)	/* the synthesizer: 0 on 2.4 GHz */
#define   MT7975_TOP_A88_SX_HI          HW_GENMASK(3, 2)	/* the synthesizer: 0 on 2.4 GHz */
#define MT7975_TOP_074                  0x074u
#define   MT7975_TOP_074_INIT           0x00000002u
#define MT7975_TOP_XO_CTRL6             0xaa4u
#define   MT7975_TOP_XO_CTRL6_INIT      0x01001fc0u
#define   MT7975_TOP_XO_CTRL6_FEM       HW_BIT(6)	/* the PHY-init tail's FEM word (below) */
/* Reads 1 after the TOP init although nothing writes it: 0x01041fc0 after 0x01001fc0, 0x01041f80
 * after the FEM word (stages TOP and INIT, 2026-11-26) [measured]; 0 at power-on. No code in the
 * patch or the WM reads or tests it (every read of 0xaa4 is a read-modify-write's or a whole-word
 * save of items 8 / 9 put back later) [static, Ghidra]. A bit the hardware sets, a status or a side
 * effect of another TOP-init write [inferred]; role unknown. A read-modify-write keeps it, as
 * MediaTek's does. */
#define   MT7975_TOP_XO_CTRL6_B18       HW_BIT(18)
#define   MT7975_TOP_CHAIN_IF_INIT      0x00000005u	/* ADIE_TOP_CHAIN_IF, as after the AFE pulse */
#define MT7975_TOP_A80                  0xa80u
#define   MT7975_TOP_A80_INIT           0x44d07000u
/* HAZARD: in TOP 0x200..0x2ff, whose reads wedge dies: written by the TOP init with these values
 * and never read. MediaTek writes 0x2c4 = 0 (and 0x2c0) once more on a path our port does not
 * have, the on-demand TTG crystal calibration WM 0xe00af9bc [static, Ghidra]. */
#define MT7975_TOP_2C4                  0x2c4u
#define   MT7975_TOP_2C4_INIT           0x00000000u
#define MT7975_TOP_2C8                  0x2c8u
#define   MT7975_TOP_2C8_INIT           0x00000072u

/* The 17 writes after ADIE_TOP_A00 and its settling time, in MediaTek's order: X(index, value). */
#define MT7975_TOP_INIT(X) \
	X(MT7975_TOP_CHBLK_28(0), MT7975_TOP_CHBLK_28_INIT) \
	X(MT7975_TOP_CHBLK_28(1), MT7975_TOP_CHBLK_28_INIT) \
	X(MT7975_TOP_CHBLK_28(2), MT7975_TOP_CHBLK_28_INIT) \
	X(MT7975_TOP_CHBLK_28(3), MT7975_TOP_CHBLK_28_INIT) \
	X(MT7975_TOP_COCLK,       MT7975_TOP_COCLK_INIT) \
	X(MT7975_TOP_XO2,         MT7975_TOP_XO2_INIT) \
	X(MT7975_TOP_A88,         MT7975_TOP_A88_INIT) \
	X(MT7975_TOP_074,         MT7975_TOP_074_INIT) \
	X(MT7975_TOP_XO_CTRL6,    MT7975_TOP_XO_CTRL6_INIT) \
	X(ADIE_TOP_CHAIN_IF,      MT7975_TOP_CHAIN_IF_INIT) \
	X(MT7975_TOP_CHBLK_24(0), MT7975_TOP_CHBLK_24_INIT) \
	X(MT7975_TOP_CHBLK_24(1), MT7975_TOP_CHBLK_24_INIT) \
	X(MT7975_TOP_CHBLK_24(2), MT7975_TOP_CHBLK_24_INIT) \
	X(MT7975_TOP_CHBLK_24(3), MT7975_TOP_CHBLK_24_INIT) \
	X(MT7975_TOP_A80,         MT7975_TOP_A80_INIT) \
	X(MT7975_TOP_2C4,         MT7975_TOP_2C4_INIT) \
	X(MT7975_TOP_2C8,         MT7975_TOP_2C8_INIT)

/* The AFE calibration pulse (patch 0x900224) is the MT7976's: ADIE_TOP_CHAIN_IF =
 * ADIE_TOP_CHAIN_IF_AFE_PULSE during, ADIE_TOP_CHAIN_IF_IDLE after, the CONN AFE words of the band
 * as for any die-0 type; on band 1 too when eFuse 0x471 == 0xa (patch 0x901bb4; secure.h
 * MT7996_EFUSE_7976_SEL; this unit's byte has never been read). [static]
 * The trims (patch 0x901838, the same routine for any die-0 type): eFuse 0xba6, if [7]: TOP
 * 0x034 [15:12] = [6:3] (adie.h ADIE_TOP_034_TRIM) and TOP 0x038 [25:23] = [2:0]; then eFuse
 * 0xba7, if [7]: TOP 0x038 [27:26] = [6:5]. Each a read-modify-write. The routine that follows
 * (0x90197a) reads 0xba7..0xba9 into WM RAM only. [static] */
#define MT7975_EFUSE_TRIM2              0xba7u	/* secure.h MT7996_EFUSE_ADIE_TRIM(0) + 1 */
#define MT7975_TOP_038_TRIM_A           HW_GENMASK(25, 23)
#define MT7975_EFUSE_TRIM_A             HW_GENMASK(2, 0)	/* of eFuse 0xba6 */
#define MT7975_TOP_038_TRIM_B           HW_GENMASK(27, 26)
#define MT7975_EFUSE_TRIM_B             HW_GENMASK(6, 5)	/* of eFuse 0xba7 */

/* ------------------------------------------------------------------------
 * The per-band TOP init's MT7975 branch (WM 0xe00b81ec, AdieSel 5 at 0xe00b82cc; the repo's
 * V:e00dbfe6, bandinit.c top_init). 121 read-modify-writes, every mask and value an immediate,
 * decoded twice independently (the RF-init trace, research/mt7975-rfinit/accesses.json, and an
 * emulation of the stock code, research/mt7975-plan/decode/phy) with the same list [static]:
 *   WF_COMM +0xd480 [19] pulsed (as for 6 and 7; TOP 0xdc4 is not touched for 5);
 *   per chain k 0..3: MT7975_BAND_TOP_CHAIN1 below;
 *   per chain k 0..3: 0x1f8 [7:0] = MT7975_BAND_TOP_1F8_LO(k);
 *   per chain k 0..3: MT7975_BAND_TOP_CHAIN2;
 *   TOP: IFMODE [15:0] = 0x2010, 0x068 [23:20] = 3, IFMODE [20] = 0, 0x068 [30] = 1, 0x4ac [18] = 0
 *   (the TOP part of the MT7976 / MT7977 branches, plus IFMODE [20]);
 *   WF_COMM +0xd49c [20] = 0, [30] = 1, [31] = 0; +0xd4a0 [21] = 0.
 * POR -> after on every chain [measured POR]: 0x1f0 0x09000900 -> 0x00105008, 0x1f4 0 -> 0, 0x1f8
 * 0 -> 0x140014xx (xx 0x8f / 0x4f / 0xff / 0xcf), 0x1fc 0x00030000 -> 0x00040000, 0x200 0x510 ->
 * 4, 0x570 0x01a00274 -> 0xc0780806, 0x574 4 -> 0x30010004, 0x578 0 -> 0x18000000; TOP 0x060 and
 * 0x4ac unchanged, 0x068 0x00300000 -> 0x40300000. Roles unknown. [read back at stage INIT,
 * 2026-11-26]
 * ------------------------------------------------------------------------ */
#define MT7975_CHAIN_1F0                0x1f0u
#define MT7975_CHAIN_1F4                0x1f4u
#define MT7975_CHAIN_1F8                0x1f8u
#define MT7975_CHAIN_1FC                0x1fcu
#define MT7975_CHAIN_200                0x200u
#define MT7975_CHAIN_570                0x570u
#define MT7975_CHAIN_574                0x574u
#define MT7975_CHAIN_578                0x578u
#define MT7975_BYTE3                    HW_GENMASK(31, 24)
#define MT7975_BYTE2                    HW_GENMASK(23, 16)
#define MT7975_BYTE1                    HW_GENMASK(15, 8)
#define MT7975_BYTE0                    HW_GENMASK(7, 0)
/* X(index, mask, value): (old & ~mask) | value, value in place. */
#define MT7975_BAND_TOP_CHAIN1(X) \
	X(MT7975_CHAIN_1F0, MT7975_BYTE3, 0x00000000u) \
	X(MT7975_CHAIN_1F0, MT7975_BYTE2, 0x00100000u) \
	X(MT7975_CHAIN_1F0, MT7975_BYTE1, 0x00005000u) \
	X(MT7975_CHAIN_1F0, MT7975_BYTE0, 0x00000008u) \
	X(MT7975_CHAIN_1F4, MT7975_BYTE3, 0x00000000u) \
	X(MT7975_CHAIN_1F4, MT7975_BYTE2, 0x00000000u) \
	X(MT7975_CHAIN_1F4, MT7975_BYTE1, 0x00000000u) \
	X(MT7975_CHAIN_1F4, MT7975_BYTE0, 0x00000000u) \
	X(MT7975_CHAIN_1F8, MT7975_BYTE3, 0x14000000u) \
	X(MT7975_CHAIN_1F8, MT7975_BYTE2, 0x00000000u) \
	X(MT7975_CHAIN_1F8, MT7975_BYTE1, 0x00001400u) \
	X(MT7975_CHAIN_1FC, MT7975_BYTE3, 0x00000000u) \
	X(MT7975_CHAIN_1FC, MT7975_BYTE2, 0x00040000u) \
	X(MT7975_CHAIN_1FC, MT7975_BYTE1, 0x00000000u) \
	X(MT7975_CHAIN_1FC, MT7975_BYTE0, 0x00000000u) \
	X(MT7975_CHAIN_200, MT7975_BYTE1, 0x00000000u) \
	X(MT7975_CHAIN_200, MT7975_BYTE0, 0x00000004u)
#define MT7975_BAND_TOP_1F8_LO          { 0x8fu, 0x4fu, 0xffu, 0xcfu }	/* [7:0] of k 0..3 */
#define MT7975_BAND_TOP_CHAIN2(X) \
	X(MT7975_CHAIN_570, HW_GENMASK(3, 0),   0x00000006u) \
	X(MT7975_CHAIN_570, HW_GENMASK(12, 4),  0x00000800u) \
	X(MT7975_CHAIN_570, HW_GENMASK(26, 16), 0x00780000u) \
	X(MT7975_CHAIN_570, HW_GENMASK(30, 28), 0x40000000u) \
	X(MT7975_CHAIN_570, HW_BIT(31),         0x80000000u) \
	X(MT7975_CHAIN_574, HW_BIT(29),         0x20000000u) \
	X(MT7975_CHAIN_574, HW_BIT(28),         0x10000000u) \
	X(MT7975_CHAIN_574, HW_BIT(16),         0x00010000u) \
	X(MT7975_CHAIN_574, HW_BIT(2),          0x00000004u) \
	X(MT7975_CHAIN_578, HW_BIT(29),         0x00000000u) \
	X(MT7975_CHAIN_578, HW_GENMASK(28, 27), 0x18000000u)
#define MT7975_TOP_IFMODE_B20           HW_BIT(20)	/* ADIE_TOP_IFMODE: cleared by the branch */

/* ------------------------------------------------------------------------
 * RF init (calibration item 0, WM 0xe00411d8: RF_INIT 0xe0041008 and RF_COMMON 0xe00410c2): the
 * tables are mt7975_rfinit.h, generated from the RF-init trace; the D-die words before them are
 * phy.h MT7996_PHY_RFIF_D414_MT7975 and the table keys. Item 0 has no read, no read-modify-write,
 * no delay and no poll on this die. [static]
 *
 * R-cal (T0[0]): MediaTek's MT7975 body is a bare ret (WM 0xe004ef60): nothing. [static]
 *
 * RC calibration (T0[1], WM 0xe004ef62; the MT7976's algorithm on other registers and another
 * measuring bank; read-modify-writes all) [static, decoded in this work]:
 *   1. M = k 1: MT7975_STROBE [10] = 0, then 1;
 *   2. M MT7975_RCCAL [29:20] = the target of the reference clock (40 MHz: 0xce, already the POR
 *      value); [0] = 1, MT7975_RCCAL_START_US (ROM delay slot 0x0081ac14), [0] = 0;
 *   3. code = M MT7975_RCCAL_RESULT [4:0];
 *   4. on k 0, k 2, k 3 (not M): MT7975_RCCAL [12:8] = code, then [16] = 1.
 * POR: MT7975_STROBE 0xfcffffff (the MT7976's ADIE_STROBE rest value), MT7975_RCCAL 0x0ce01000
 * (target 0xce, code 16), MT7975_RCCAL_RESULT 0x00100210 (the MT7976 0xece layout: [4:0] =
 * [20:16], [9:5] = 0x10). [measured]
 * ------------------------------------------------------------------------ */
#define MT7975_RCCAL_BANK               1u
#define MT7975_STROBE                   0x168u	/* the MT7976's ADIE_STROBE (0x171) */
#define   MT7975_STROBE_RCCAL_PREP      HW_BIT(10)
#define MT7975_RCCAL                    0xe20u	/* the MT7976's 0xe50 [9:0] and 0xe51 in one word */
#define   MT7975_RCCAL_START            HW_BIT(0)
#define   MT7975_RCCAL_CODE             HW_GENMASK(12, 8)
#define   MT7975_RCCAL_SW               HW_BIT(16)
#define   MT7975_RCCAL_TARGET           HW_GENMASK(29, 20)
#define MT7975_RCCAL_START_US           40u
#define MT7975_RCCAL_RESULT             0xfc8u
#define   MT7975_RCCAL_RESULT_CODE      HW_GENMASK(4, 0)
/* The target by the reference clock in Hz (WM 0xe004efba..0xe004efec, 0xe004f13c..0xe004f14e):
 * the MT7976's table without 52 and 80 MHz; any other clock writes 0. adie.h ADIE_RCCAL_REF_HZ. */
#define MT7975_RCCAL_TARGET_OF(hz) \
	((hz) == 24000000u ? 0x07cu : (hz) == 25000000u ? 0x081u : (hz) == 26000000u ? 0x086u : \
	 (hz) == 40000000u ? 0x0ceu : 0u)
/* TRIM (rfctl.c rfctl_trim) sets the code by hand where the calibration put it: MT7975_RCCAL [12:8]
 * with MT7975_RCCAL_SW, on k 0, k 2 and k 3, and reads k 1's word. Why not on k 1: MediaTek's
 * MT7976 body writes its code to all five banks, its measuring bank k 0 included (WM 0xe0050b3e),
 * while the MT7975 body, written out bank by bank, writes k 0, then k 2, then k 3 and never k 1
 * (WM 0xe004ef62) [static, Ghidra]: on this die the measuring bank's 0xe20 is the measurement's
 * (its target and start bits), and nothing ever writes its code field or [16]. Whether chain 1's
 * filter takes a code from there, and what [16] would do on the bank that measures, is [unknown];
 * a write MediaTek never makes is not made: chain 1 keeps the code its own measurement gives it
 * (TRIM then moves three of the four chains).
 * On the unit [measured 2026-11-27, research mt7975-plan/controls/results/trim-2.json]: the
 * calibration gave 17 on k 0, 2, 3 and k 1 read 16; TRIM 11, 14, 17, 20 and 23 each wrote k 0, 2,
 * 3 (11: 0x0ce10b00) and left k 1 (0x0ce01000), and the calibrated code went back afterwards.
 * Which way the code moves the corner is NOT established: under FILTER 80 at 160 Msps chain 0's
 * noise floor fell 3 dB at about +-48, +-54, +-45, +-45 and +-49 MHz at those five codes, and the
 * untrimmed chain 1's at +-40 to +-52 MHz in the same runs, so the code's effect is within what
 * the measurement scatters on a busy band. No line of chain 0's own appeared at any code (no
 * oscillating filter). An earlier run (trim-1.json) read +-15 MHz at code 11: that was the DC line
 * in a floor estimate that had not taken each slice's mean out, not the filter. */
#define MT7975_RCTRIM_SKIP_BANK         MT7975_RCCAL_BANK
#define MT7975_RCTRIM_CODE_MAX          31u	/* MT7975_RCCAL_CODE's 5 bits */

/* ------------------------------------------------------------------------
 * The PHY-init tail [static, decoded in this work: research/mt7975-plan/decode/phy]
 *
 * FEM words (WM 0xe00aadf8 -> 0xe00aad2e, taken for SKU [0], conn.h CBTOP_PAD_GPIO_SKU_FEM_ALT;
 * the repo's V:e00cd44e): TOP MT7975_TOP_XO_CTRL6 [6], then MT7975_TOP_COCLK [1], each a
 * read-modify-write, = !(EEPROM 0x199 [2]) (phy.h MT7996_PHY_EE_199_FEM); dies 1 and 2 as on 677.
 * This board ([2] = 1): 0x01001fc0 -> 0x01001f80, 0x30000aaa -> 0x30000aa8.
 *
 * E90 (WM 0xe00bdf78 -> 0xe0127ee2; the repo's V:e00e2314 -> V:e0130752): on AdieSel row [0] = 1
 * (577) and band 0 the word is MT7975_CHAIN_ED0, not ADIE_CHAIN_E90. Per chain k 0..3, in order:
 *   mode 2: read-modify-write, ED0 [30] = !flag, flag = EEPROM 0x199 [3] (MT7996_PHY_EE_199_E90);
 *   flag 1 only: mode 0: read-modify-write, ED0 [14:8] = A; mode 1: read ED0 (L = [7:0]), then 16
 *   whole words at MT7975_E90_RAMP(i): byte j of word i = ((0x10 - L * B + (4 i + j) * B) >> 5)
 *   & 0xff (32-bit arithmetic); all 0 when B = 0.
 * A = EEPROM MT7975_EE_E90_A(k), B = EEPROM MT7975_EE_E90_B(k): plain bytes, no computation, so
 * static given the EEPROM image (whether anything rewrites them in MediaTek's buffer before the
 * tail is [unknown]). This board takes flag 1 (0x199 = 0x0c). After RF init (ED0 = 0x01620214, L =
 * 0x14) with B = 0x20 the ramp runs 0xefeeedec .. 0x2b2a2928 and overwrites RF_COMMON's values of
 * 0xe50..0xe8c [static: the PHY-init tail runs after item 0, as the W1700K's trace measured for the
 * MT7976's E90 word]. Roles unknown.
 * ------------------------------------------------------------------------ */
/* MediaTek's WM runs the E90 path once per band at boot too, before the host's EEPROM arrives (WM
 * 0xe0092204 -> 0xe009b8aa -> 0xe009b790 -> 0xe01208bc), with an empty buffer and the AdieSel row
 * byte still 0: on band 0 that takes the MT7976 form, chain ADIE_CHAIN_E90 (0xe90) [30] = 1 on k
 * 0..3 of die 0, a register of unknown role on this die (0 at power-on) that nothing later rewrites
 * [static, Ghidra]; our stage INIT writes it as that pass does, first in the common init. Item 0
 * runs before the tail's E90 and FEM words on a cold load (the EEPROM command's handler WM
 * 0xe010fe18: the PHY init with item 0, then the tail table 0xe014f968 per band), and nothing writes
 * the EEPROM buffer's E90 bytes between the host's load and the tail [static, Ghidra]. */
#define MT7975_CHAIN_ED0                0xed0u
#define   MT7975_ED0_B30                HW_BIT(30)
#define   MT7975_ED0_A                  HW_GENMASK(14, 8)
#define   MT7975_ED0_L                  HW_GENMASK(7, 0)
#define MT7975_E90_RAMP(i)              (0xe50u + 4u * (i))	/* i 0..15 */
#define MT7975_E90_RAMP_WORDS           16u
#define MT7975_E90_RAMP_ORIGIN          0x10u
#define MT7975_E90_RAMP_SHIFT           5u
#define MT7975_EE_E90_A(k)              (0x803u + 0x1cu * (k))	/* host EEPROM image, band 0 */
#define MT7975_EE_E90_B(k)              (MT7975_EE_E90_A(k) + 1u)

/* ------------------------------------------------------------------------
 * The channel set's A-die RX part (WM 0xe00b8f8e from rx_setup 0xe00ba516, AdieSel 5 branch
 * 0xe00b8fda..0xe00b93fc; the repo's V:e00dcd88, chanset.c rx_adie), as the channel set calls it
 * (its first argument 0) [static, emulated against the stock code: research/mt7975-plan/decode/phy]:
 *   TOP MT7975_TOP_064 [15:0] = 0xffff (read-modify-write; 0x33cc is the other caller mode, which
 *   the channel set never takes);
 *   per chain k 0..3: MT7975_CHAIN_C38 [31:30] = 3; MT7975_CHAIN_578 [31] = 1, then 0;
 *   MT7975_CHAIN_C38 [31:30] = 0; then by the BW class (MT7975_RXF_*):
 *   MT7975_CHAIN_160 [31:30], MT7975_CHAIN_B04 [7:6], MT7975_CHAIN_B00 [29:24] (read-modify-writes),
 *   MT7975_CHAIN_E2C and MT7975_CHAIN_E30 (whole words).
 * POR: TOP 0x064 0x00007777, 0xc38 0x0000d0d0, 0x160 0, 0xb04 0x1f0f8700, 0xb00 0x0f402000, 0xe2c
 * = 0xe30 = 0x10001000 [measured]. 0xb04 [7:6] and 0xb00 [29:24] follow the BW class as the
 * MT7976's ADIE_RX_BW does: the filter's candidates [inferred]. [read back at stage ON,
 * 2026-11-26]
 * ------------------------------------------------------------------------ */
#define MT7975_TOP_064                  0x064u
#define   MT7975_TOP_064_LO             HW_GENMASK(15, 0)
#define   MT7975_TOP_064_CHSET          0xffffu
#define MT7975_CHAIN_C38                0xc38u
#define   MT7975_C38_HI                 HW_GENMASK(31, 30)
#define   MT7975_C38_HI_PULSE           3u
#define   MT7975_578_B31                HW_BIT(31)	/* MT7975_CHAIN_578 */
#define MT7975_CHAIN_160                0x160u
#define   MT7975_160_BW                 HW_GENMASK(31, 30)
#define   MT7975_160_SX                 HW_BIT(29)	/* the synthesizer: 0 on 2.4 GHz */
#define MT7975_CHAIN_B04                0xb04u
#define   MT7975_B04_BW                 HW_GENMASK(7, 6)
#define MT7975_CHAIN_B00                0xb00u
#define   MT7975_B00_BW                 HW_GENMASK(29, 24)
#define MT7975_CHAIN_E2C                0xe2cu
#define MT7975_CHAIN_E30                0xe30u
/* By MediaTek's BW class (phy_chan.h MT7996_CHSET_BW20..BW160: 0..3): X(class, 0x160 [31:30],
 * 0xb04 [7:6], 0xb00 [29:24], 0xe2c = 0xe30). MediaTek's code takes 6 and 7 as BW20 and anything
 * else from 3 up as BW160; our channel set passes 0..3 only. */
#define MT7975_RXF_ROWS(X) \
	X(0u, 0u, 0u, 0x08u, 0x10001000u) \
	X(1u, 1u, 1u, 0x10u, 0x10001000u) \
	X(2u, 2u, 2u, 0x20u, 0x10001000u) \
	X(3u, 3u, 2u, 0x20u, 0x10141014u)
#define MT7975_RXF_CLASSES              4u

/* ------------------------------------------------------------------------
 * The analog RX filter: FILTER (rfctl.c rfctl_filter), ours.
 *
 * MediaTek sets this die's filter by the bandwidth class alone: the five class words above are
 * written by the channel set's A-die part and by nothing else, and read by nothing, in the patch
 * or the WM (0x160 is saved and put back whole by calibration items 8 / 9, and its [29] is the
 * synthesizer's; no other access to 0xb04, 0xb00, 0xe2c or 0xe30 exists) [static, Ghidra]. In
 * the MT7976 branch of the same function the class goes to ADIE_RX_BW, that die's filter code
 * (ADIE_CHSET_933 = 2 whatever the class) [static]. On the unit the noise floor followed the
 * class: within 6 dB over about +-16 MHz at class 0, -34..+28 at 1, +-41 at 2 (2026-11-26)
 * [measured]. FILTER's rows, the quiet floor's -6 dB points at 320 Msps (2026-11-27, in a busy
 * band, so rough; research mt7975-plan/controls/results/corners-1.json) [measured]: row 0 (20 MHz)
 * -37.5..+32.5 MHz, row 1 (40) -60..+60, row 2 (80) -85..+65, row 3 (160) -115..+142.5; at the
 * sample rates, 40 Msps row 0 -11.9..+12.5 and row 1 -13.8..+19.1, 80 Msps row 1 -26.9..+30 and
 * row 2 -28.8..+28.8, 160 Msps row 2 -42.5..+43.8 and row 3 -51.3..+50. The rows widen in order,
 * each wider than its class's channel. Nothing marks any of the five as other than a filter
 * setting, so FILTER writes them all, from the row of MT7975_RXF_ROWS its code names (code c: 20
 * << c MHz, ADIE_RX_BW_CODE_*, as on the other dies), per chain in the channel set's order
 * [inferred]. Which word moves the corner how is [unknown]: 0xb04 [7:6] and 0xb00 [29:24] step
 * with the class as the MT7976's code does, rows 2 and 3 differ only in 0x160 [31:30] and 0xe2c /
 * 0xe30.
 * Code 4 (320 MHz) has no row: MediaTek's code takes every class from 3 up as BW160, and nothing
 * wider is decoded or measured (the MT7976's widened 320 MHz filter, mt7976.h, was found on the
 * bench, on another die's registers). So FILTER 320 writes row 3, the 160 MHz filter, and reads
 * back 3 in 0x160 [31:30]; MT7975_FILTER_MAX_MHZ is what band 0 then has.
 * SETUP and RATE still write the class's row by the bandwidth (MediaTek's channel set, as it was:
 * tests/data/mt7975 pins those accesses), so a filter of FILTER's lasts until the next SETUP or
 * RATE of the band: the host gives band 0 its filter after each (host/w1700k/controller.py), not
 * before as on the other bands.
 * Read back: every chain's 0x160, 0xb04, 0xb00 and 0xe2c, the 16 result words an RF op has
 * (0xe30 is written with 0xe2c's value). On the unit every row read back as written on every chain,
 * 0xe30 equal to 0xe2c and nothing else of the words changed [measured 2026-11-27].
 * ------------------------------------------------------------------------ */
#define MT7975_RXF_CODE_MAX             3u	/* the BW160 row: FILTER's code 4 takes it too */
#define MT7975_FILTER_MAX_MHZ           160u

/* ------------------------------------------------------------------------
 * Synthesizer: calibration item 10's MT7975 body (WM 0xe003e2c8 -> 0xe004dd40 -> 0xe004d45a),
 * which the channel flow calls with P[0] = 0 (every LO below 4850 MHz), P[1] = 3 and P.u32[0xc]
 * = the LO in kHz; the BW class is not read [static, decoded in this work:
 * research/mt7975-plan/decode/synth]. 107 accesses per tune, in this order:
 *   D-die: two reads of WF_COMM +0xd414 (a log gate; left out by our port, as on the MT7976),
 *     phy.h MT7996_PHY_SX0_FREQ_KHZ = kHz, MT7996_PHY_SX0_PARAM = MT7975_SX_PARAM (storage);
 *   TOP MT7975_TOP_A88 [1:0] = 0, then [3:2] = 0; k 3 MT7975_CHAIN_240 [31:28] = 0xa;
 *   k 2, then k 3: MT7975_CHAIN_950 [30:29] = 0, MT7975_CHAIN_204 [23:22] = 2, then [13:11] = 4;
 *   k 0: MT7975_CHAIN_160 [29] = 0; the presets MT7975_SX_C60 / C68 / C74 (whole words),
 *   MT7975_SX_C44 [2] = 0 (read-modify-write), MT7975_SX_D04 / D08 / D0C (whole words, RF_COMMON's
 *   values again);
 *   k 0: the words MT7975_SX_INT = EN | N << 20 | F, MT7975_SX_VT = VT, MT7975_SX_C7C;
 *   k 0: MT7975_SX_D20 [2] = 0; MT7975_SX_CC4 [30] = 1; MT7975_SX_CE0 = MT7975_SX_CE0_K0;
 *     MT7975_SX_CE4 = MT7975_SX_CE4_VAL; MT7975_SX_CC4 [29] = 1; the done poll; MT7975_SX_CC4 [29]
 *     = 0, [30] = 0; MT7975_SX_D20 [2] = 1; MT7975_SX_CE0 = 0;
 *   k 1, 2, 3: MT7975_CHAIN_160 [29] = 0; MT7975_SX_D20 [2] = 0; MT7975_SX_CC4 [30] = 1;
 *     MT7975_SX_CE0 = MT7975_SX_CE0_LO; MT7975_SX_CC4 [29] = 1; the done poll; MT7975_SX_CC4 [29]
 *     = 0, [30] = 0; MT7975_SX_D20 [2] = 1.
 * The done poll (helper WM 0xe00361a6, the MT7976's lock wait with the same arguments): 10 us,
 * then three rounds of reading MT7975_SX_DONE until [21] is set, 1 us after each, under one
 * deadline of 1 ms. Its outcome is recorded in WM RAM and nothing reads it in the channel set;
 * the tune goes on either way. No status word is read after the tune: the MT7975's lock or VCO
 * state indication beyond the done flag is [unknown]: nothing in the patch or the WM reads 0xd7c
 * but this poll, nor 0xd70..0xd78, nor 0xc6c [static, Ghidra]. On the unit (stage ON, 2026-11-26)
 * [measured]: the done flag set after every TUNE at 2400..2500 MHz in 10 MHz steps and at 2412,
 * 2437, 2462, 2484; 0xd70 = 0xd74, [31:16] falling steadily with the LO (0x94e5 at 2400 MHz,
 * 0x84e1 at 2437, 0x6559 at 2500: a VCO band code [inferred]), 0xd78 = 0, 0xd7c [4:0] live (0..4
 * then; 0..7 over ten reads at one lock, 2026-11-28: two reads of the word differ there); the
 * LO received where asked (a 20 MHz Wi-Fi channel at channel 6). POR 0xd7c = 0x40150000 /
 * 0x40000000 / 0x40000000 / 0x401d0000.
 * Words: N.F = f_LO / 30 MHz in Q20 (N [29:20], F [19:0]), VT = 8 floor(f_LO / MHz) + 1, which is
 * an 80 MHz PFD and LO = 3/8 VCO with the MT7976's VT unit (sx.h ADIE_SX_INT_VT) [inferred]; the
 * VCO then runs 6432..6624 MHz over channels 1..14. MediaTek floors the LO to 500 kHz first; the
 * word resolves 30 MHz / 2^20 = 28.6 Hz [static field width]. The POR of the second instance at
 * 0xc28 / 0xc2c (0x06e99999 / 0x67b1) is exactly this code's words for 5530 MHz, which confirms
 * the layout [measured + static]. MediaTek tunes 2412..2484 MHz; the lock range on the unit, and
 * what the words read at its edges, are below (MT7975_SX_D70_*, MT7975_LO_TUNE_*).
 * ------------------------------------------------------------------------ */
#define MT7975_CHAIN_240                0x240u
#define   MT7975_240_HI                 HW_GENMASK(31, 28)
#define   MT7975_240_HI_SX              0xau
#define MT7975_CHAIN_950                0x950u
#define   MT7975_950_F30_29             HW_GENMASK(30, 29)
#define MT7975_CHAIN_204                0x204u
#define   MT7975_204_F23_22             HW_GENMASK(23, 22)
#define   MT7975_204_F23_22_SX          2u
#define   MT7975_204_F13_11             HW_GENMASK(13, 11)
#define   MT7975_204_F13_11_SX          4u
#define MT7975_SX_C44                   0xc44u
#define   MT7975_SX_C44_B2              HW_BIT(2)
#define MT7975_SX_C60                   0xc60u
#define   MT7975_SX_C60_2G4             0x1a401505u
#define MT7975_SX_C68                   0xc68u
#define   MT7975_SX_C68_2G4             0x40000010u
#define MT7975_SX_C74                   0xc74u
#define   MT7975_SX_C74_2G4             0x03481409u
#define MT7975_SX_D04                   0xd04u
#define   MT7975_SX_D04_2G4             0x33445566u
#define MT7975_SX_D08                   0xd08u
#define   MT7975_SX_D08_2G4             0x67773344u
#define MT7975_SX_D0C                   0xd0cu
#define   MT7975_SX_D0C_2G4             0x55666777u
#define MT7975_SX_INT                   0xc6cu
/* [31] is written 1 at every tune and reads back 0 (0x0513bbbc after 0x8513bbbc, stage ON) [measured]:
 * a load strobe that clears itself, as the MT7976's ADIE_SX_FRAC_LOAD [inferred]. */
#define   MT7975_SX_INT_EN              HW_BIT(31)
#define   MT7975_SX_INT_N               HW_GENMASK(29, 20)
#define   MT7975_SX_INT_F               HW_GENMASK(19, 0)
#define MT7975_SX_FRAC_BITS             20u
#define MT7975_SX_VT                    0xc70u
#define   MT7975_SX_VT_VAL              HW_GENMASK(15, 0)
#define MT7975_SX_C7C                   0xc7cu
#define   MT7975_SX_C7C_2G4             0x0000a0a0u	/* rows 0 of the stack table's two byte rows */
#define MT7975_SX_D20                   0xd20u
#define   MT7975_SX_D20_B2              HW_BIT(2)
#define MT7975_SX_CC4                   0xcc4u
#define   MT7975_SX_CC4_START           HW_BIT(29)
#define   MT7975_SX_CC4_B30             HW_BIT(30)
#define MT7975_SX_CE0                   0xce0u
#define   MT7975_SX_CE0_K0              0x763b3421u	/* its POR value; 0x98763421 on another caller's path */
#define   MT7975_SX_CE0_LO              0x000000dcu	/* k 1..3 */
#define MT7975_SX_CE4                   0xce4u
#define   MT7975_SX_CE4_VAL             0x0065dc98u	/* RF init's value; 0x000065dc on another caller's path */
#define MT7975_SX_DONE                  0xd7cu
#define   MT7975_SX_DONE_FLAG           HW_BIT(21)
/* Read after a tune by our TUNE as candidates for the lock or VCO state [inferred]; POR k 0: 0xd70
 * [1] = 1 (chains 0 and 3), 0xd74 / 0xd78 (k 0 values in tests/data/mt7975/die0-por.txt). */
#define MT7975_SX_D70                   0xd70u
#define MT7975_SX_D74                   0xd74u
#define MT7975_SX_D78                   0xd78u
/* 0xd70 and 0xd78 by the unit's tunes [measured 2026-11-26 / 27, 2150..2850 MHz, research
 * mt7975-plan/loedges/results/sweep-1.json; roles inferred]. 0xd70 equals 0xd74 at every lock:
 *   [1:0] 0 at every lock; 1 at every LO from 2191.3 MHz down, 2 from 2823.91 MHz up (the places of
 *     the MT7976's VCO too low / too high, sx.h ADIE_SX_STATUS);
 *   [22:13] the VCO band code, falling about one per MHz (1022 at 2210.05 MHz, 809 at 2400, 714 at
 *     2500, 536 at 2733.98, 516 at 2775), at its rail 1023 from 2209.95 MHz down to 2191.4 and at 0
 *     from 2800 MHz up to 2823.82; [31:23] its low 9 bits again; [12:0] 0x1840 at every lock.
 * 0xd78 reads 0 at every LO up to 2733.98 MHz and 0x12 or 0x09 from 2734.07 MHz up (two 3-bit
 * fields, 2 and 2 or 1 and 1; role [unknown]); at 2733.98 MHz one read of three gave 0x12, so its
 * edge is not sharp. The done flag MT7975_SX_DONE_FLAG was set at every LO, locked or not: it says
 * that the lock step ran, not that it locked. The host takes a lock as the done flag set, [1:0] = 0,
 * the code off its rails and 0xd78 = 0 (host/w1700k/rf.py); the firmware judges none of it. */
#define   MT7975_SX_D70_STATE           HW_GENMASK(1, 0)
#define   MT7975_SX_D70_CODE            HW_GENMASK(22, 13)
#define   MT7975_SX_D70_CODE_RAIL       0x3ffu	/* the low rail; the high one is 0 */
#define MT7975_SX_DONE_SETTLE_US        10u
#define MT7975_SX_DONE_ROUNDS           3u
#define MT7975_SX_DONE_GAP_US           1u
#define MT7975_SX_DONE_TIMEOUT_US       1000u
#define MT7975_SX_PARAM                 3u	/* P[1], to phy.h MT7996_PHY_SX0_PARAM */
#define MT7975_PFD_KHZ                  80000u	/* [inferred] */
#define MT7975_RATIO_NUM                3u	/* LO = 3/8 VCO [inferred] */
#define MT7975_RATIO_DEN                8u
#define MT7975_LO_STEP_KHZ              30000u	/* N.F = f_LO / 30 MHz: PFD * num / den */
/* The LO range our TUNE takes: beyond the die's lock span, which the host finds on each unit at load
 * by the words above (host/w1700k/controller.py Controller._probe_lock), as on the MT7976. On the
 * unit [measured 2026-11-27, MT7975_SX_D70_* above]: a lock from 2210.05 to 2733.98 MHz, the code
 * at a rail down to 2191.4 and up to 2823.82 MHz, no lock state beyond; every LO tuned from 2150
 * to 2850 MHz left band 0 to lock and stream normally after. The range is that tuned span: 41 MHz
 * below the lowest LO any word reached and 26 MHz above the highest, room for other dies' edges
 * (the MT7976's differ by tens of MHz from die to die), and no farther than was tuned on the unit.
 * Not yet confirmed with a signal at the edges. */
#define MT7975_LO_TUNE_MIN_MHZ          2150u
#define MT7975_LO_TUNE_MAX_MHZ          2850u
/* No HOLD on this die: rfctl.c rfctl_hold refuses band 0's MT7975. Its frequency words alone do
 * not move this synthesizer [measured 2026-11-27, research mt7975-plan/controls/results/hold-1.json]:
 * locked at 2437 MHz, then the SX mailbox word, VT and the INT word with its load strobe (0xc6c
 * [31]) for 2438 MHz and 500 us: the band code (0xd70 [31:16] 0x84e1) and the done word as before,
 * and the spectrum moved -39 kHz (one bin), not +1 MHz. MediaTek's code moves it only by the
 * whole tune: every channel set runs it with its lock step on every chain [static, Ghidra]. A
 * tune of band 0 locks again. */

/* ------------------------------------------------------------------------
 * Chain-state words (TRANSMIT above) and the guard's rule for them.
 * ------------------------------------------------------------------------ */
#define MT7975_CHAIN_STATE_STBY         0x1d4u
#define MT7975_CHAIN_STATE_TX           0x1d8u	/* the transmit template */
#define MT7975_CHAIN_STATE_RX           0x1dcu
#define MT7975_CHAIN_STATE_RX2          0x1e0u
#define MT7975_CHAIN_STATE_SW           0x1e4u	/* software state (the MT7976's ADIE_CHAIN_EN) */
#define MT7975_CHAIN_STATE_OVR          0x1e8u	/* override (the MT7976's ADIE_CHAIN_OVR) */
/* The chain's state in force, read: the template the D-die selects, or the software state under the
 * override [inferred from these readings]. POR 0x000023c1 on every chain (the standby template).
 * After the host's load (band 0 at 2437 MHz, its DCOC run) [measured 2026-11-27]:
 * k 0..2 0x0013fbcb (RF init's receive template 0x1dc, bit 20 included), k 3 0x0013fb0b, its [7:6]
 * clear; the same with band 1 selected. k 3's [7:6] clear come with SETUP, not with the DCOC: on a
 * power-cycled unit [measured 2026-11-28] every chain read 0x001023c5 after BRINGUP (RF init's
 * standby template 0x1d4) with k 3's MT7975_CHAIN_240 at 0; after SETUP k 0..2 the same and k 3
 * 0x00102305 with MT7975_CHAIN_240 = 0xa0000000 (the channel set's [31:28] = 0xa, the one k 3 word
 * no other chain gets); the DCOC left all of it as it was. What [7:6] enable is [unknown]. */
#define MT7975_CHAIN_STATE_NOW          0x250u
/* The bits the guard keeps out of every chain-state write: the MT7976's transmit blocks and
 * detectors (rfmodes.h ADIE_CHAIN_EN_TX_MASK, _TXDET_A, _TXDET_B). Stricter than this die needs:
 * its bits 2 and 20 are in RF init's standby template as well and 20 in its receive template, so
 * only 19 and 21..24 are the transmit template's alone (MT7975_CHAIN_STATE_TX_ONLY), the
 * detectors in none [measured]. Kept: nothing of ours writes 2 or 20 to a chain-state word (the
 * templates are RF init's, which the guard does not judge), MediaTek's own software receive states
 * here (0x8003fbcb / 0x0003fbcb) have neither, and what 20 enables is [unknown]. */
#define MT7975_CHAIN_STATE_TX_BITS      (ADIE_CHAIN_EN_TX_MASK | ADIE_CHAIN_EN_TXDET_A | ADIE_CHAIN_EN_TXDET_B)
/* Of a state read on this die (0x250, the templates): the transmit template's own bits; with a
 * detector bit, a transmit state. */
#define MT7975_CHAIN_STATE_TX_ONLY      0x01e80000u	/* bits 19, 21..24 */
/* A chain-state word: one of the templates, the software pair or the state in force. */
#define MT7975_IS_CHAIN_STATE(i) \
	(((i) >= MT7975_CHAIN_STATE_STBY && (i) <= MT7975_CHAIN_STATE_OVR) || (i) == MT7975_CHAIN_STATE_NOW)

/* A chain under software control, as MediaTek takes one (the RX DC calibrations' bodies, WM
 * 0xe004e48e coarse and 0xe004e00c fine, on the chain they calibrate) [static, Ghidra]:
 *   MT7975_CHAIN_STATE_SW = MT7975_CHAIN_SW_RX (coarse; the fine body writes 0x8003fbcb, the same
 *   with the DC-calibration bit 31, rfmodes.h ADIE_CHAIN_EN_RX_DCOC), a whole word; then
 *   MT7975_CHAIN_STATE_OVR [31] = 1, a read-modify-write;
 * and hands it back with calibration item 9's restore (WM 0xe0038f00, called at each body's end):
 * per chain the saved MT7975_CHAIN_STATE_OVR, then the saved MT7975_CHAIN_STATE_SW, whole words
 * (its lists WM 0xe006cb00 and 0xe006ca68 hold 0x1e8 before 0x1e4), 0 and 0 at rest [measured
 * POR]. The MT7976's DC calibration takes its chain the same way (0x010 = 0x8003fbcb, then 0x011 =
 * 0x80000000, WM 0xe004fb82). No transmit bit (MT7975_CHAIN_STATE_TX_BITS) in any of them.
 * REPHASE (rfctl.c rfctl_rephase) takes the chain as MediaTek does, holds it receiving, and gives
 * it back as the MT7976's REPHASE does: the blocks off (SW = 0) while still under software
 * control, then OVR = 0. That off moment is what starts the chain's LO path again on the MT7976
 * [measured there]; MediaTek's own release (OVR first) has none, the chain going from software
 * receive straight to the D-die's [static]. Every value is one MediaTek writes there; the order of
 * the release is the MT7976's. On the unit 22 REPHASEs each left the chain in one of two states
 * half a turn apart (12 and 10 times, none between), as on the MT7976 [measured 2026-11-27]. */
#define MT7975_CHAIN_OVR_MANUAL         HW_BIT(31)
#define MT7975_CHAIN_SW_RX              ADIE_CHAIN_EN_RX	/* 0x0003fbcb */

#endif
