/* SPDX-License-Identifier: MIT */
/* reduce16_words(src, dst, bytes, shift): `bytes` (a multiple of 64) of raw beats to half of that
 * as an 8-bit radio-reduced chunk's data (include/hw/mt7996/iq_format.h MT7996_IQ_CHUNK_RADIO16_BYTES;
 * the model is iq_radio16_encode in iq_reduce.h, and tests/test_firmware_kernels.py runs this code
 * against it). Every sample is cut to the 8 bits of I and of Q from bit `shift` up (0..6), and two
 * samples make one word,
 *   f = ((w0 >> shift) & 0x00ff00ff) | ((w1 << (8 - shift)) & 0xff00ff00).
 * 67 instructions for 16 samples against reduce14_words' 87: nothing is folded into spare bits.
 * Caller-saved registers only.
 */
	.text
	.globl reduce16_words
reduce16_words:
	add t5, a0, a2
	li a6, 0x00ff00ff
	slli t6, a6, 8
	li a7, 8
	sub a7, a7, a3
1:
	lw t0, 0(a0)
	lw t1, 4(a0)
	lw t2, 8(a0)
	lw t3, 12(a0)
	srl t0, t0, a3
	lw t4, 16(a0)
	sll t1, t1, a7
	lw a2, 20(a0)
	srl t2, t2, a3
	lw a4, 24(a0)
	sll t3, t3, a7
	lw a5, 28(a0)
	srl t4, t4, a3
	sll a2, a2, a7
	and t0, t0, a6
	srl a4, a4, a3
	and t1, t1, t6
	sll a5, a5, a7
	and t2, t2, a6
	and t3, t3, t6
	and t4, t4, a6
	and a2, a2, t6
	and a4, a4, a6
	and a5, a5, t6
	or t1, t0, t1
	or t3, t2, t3
	or a2, t4, a2
	sw t1, 0(a1)
	or a5, a4, a5
	sw t3, 4(a1)
	sw a2, 8(a1)
	sw a5, 12(a1)
	lw a2, 32(a0)
	lw t3, 36(a0)
	lw a4, 40(a0)
	lw t1, 44(a0)
	srl a2, a2, a3
	lw t4, 48(a0)
	sll t3, t3, a7
	lw t2, 52(a0)
	srl a4, a4, a3
	lw t0, 56(a0)
	sll t1, t1, a7
	lw a5, 60(a0)
	srl t4, t4, a3
	sll t2, t2, a7
	and a2, a2, a6
	srl t0, t0, a3
	and t3, t3, t6
	sll a5, a5, a7
	and a4, a4, a6
	and t1, t1, t6
	and t4, t4, a6
	and t2, t2, t6
	or t3, a2, t3
	or t1, a4, t1
	or t2, t4, t2
	and t0, t0, a6
	sw t3, 16(a1)
	and a5, a5, t6
	sw t1, 20(a1)
	or a5, t0, a5
	sw t2, 24(a1)
	sw a5, 28(a1)
	addi a0, a0, 64
	addi a1, a1, 32
	bltu a0, t5, 1b
	ret
