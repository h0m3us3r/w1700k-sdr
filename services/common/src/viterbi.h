/* SPDX-License-Identifier: MIT */
/* 802.11's convolutional code: rate 1/2, constraint length 7, generators 133 and 171 (octal),
 * used by every OFDM rate (IEEE Std 802.11, 17.3.5.6). Puncturing is the caller's: a punctured
 * position is handed to the decoder as a soft value of 0.
 */
#ifndef SNIFFER_VITERBI_H
#define SNIFFER_VITERBI_H

#include <stdint.h>

struct viterbi;

/* A decoder for messages of up to max_bits; NULL without memory. */
struct viterbi *viterbi_new(int max_bits);
void viterbi_free(struct viterbi *v);

/* Decode nbits message bits from 2 * nbits soft values (A then B of every bit; positive: a one,
 * 0: unknown; the magnitude is the confidence, at most 127). The encoder started in state 0.
 * end_state: the state it ended in (0 after six zero tail bits), or -1 if unknown, when the
 * likeliest is taken. bits: one message bit per octet. 0, or -1 if nbits is out of range.
 */
int viterbi_decode(struct viterbi *v, const int8_t *soft, int nbits, uint8_t *bits, int end_state);

/* The encoder: 2 * nbits coded bits, one per octet, from state 0. */
void viterbi_encode(const uint8_t *bits, int nbits, uint8_t *coded);

#endif
