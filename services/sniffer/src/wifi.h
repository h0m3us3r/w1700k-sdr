/* SPDX-License-Identifier: MIT */
/* The software 802.11 receiver's common ground: one Wi-Fi channel as a stream of complex
 * samples at 20 Msps, what a received PPDU is reported as, and the two receivers (ofdm.c,
 * dsss.c) behind the search for a preamble (phy.c).
 *
 * What is received: DSSS and CCK (1, 2, 5.5, 11 Mbit/s, long and short preamble), OFDM (6 to
 * 54 Mbit/s), and HT mixed format with one spatial stream in 20 MHz, convolutional coding, either
 * guard interval (MCS 0 to 7), A-MPDUs included. What is only recognised and reported without
 * its payload: HT with more streams, 40 MHz, LDPC or STBC, and VHT, HE and EHT PPDUs, which one
 * receive chain and this decoder cannot demodulate.
 */
#ifndef SNIFFER_WIFI_H
#define SNIFFER_WIFI_H

#include <complex.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef float complex cf;

#define WIFI_FS			20000000.0	/* samples a second of a channel stream */
#define WIFI_PSDU_MAX		65535		/* octets: the longest HT PSDU */
#define WIFI_LEGACY_PSDU_MAX	4095		/* octets: L-SIG's and the DSSS PLCP's longest */

enum wifi_format {
	WIFI_FMT_DSSS = 1,	/* clause 15 / 16: Barker or CCK */
	WIFI_FMT_OFDM,		/* clause 17 */
	WIFI_FMT_HT_MF,		/* clause 19, mixed format */
	WIFI_FMT_VHT,
	WIFI_FMT_HE,
	WIFI_FMT_EHT,		/* or later: L-SIG repeated, its length a multiple of three */
};

#define WIFI_PEEK		16		/* octets of a PSDU a caller may judge it by: frame control,
						 * duration, the receiver's address and the transmitter's */

enum wifi_why {			/* why a PPDU comes without its PSDU */
	WIFI_WHY_DECODED = 0,
	WIFI_WHY_UNSUPPORTED,	/* a format, stream count or coding this receiver does not demodulate */
	WIFI_WHY_SHED,		/* the receiver was behind, and the caller let it go (struct wifi_cfg) */
	WIFI_WHY_TRUNCATED,	/* the samples ended before the PPDU did */
	WIFI_WHY_UNWANTED,	/* its first octets were not what the caller asked for (struct wifi_cfg) */
};

struct wifi_ppdu {
	uint8_t format;		/* enum wifi_format */
	uint8_t why;		/* enum wifi_why */
	uint8_t short_preamble;	/* DSSS */
	uint8_t mcs, short_gi, aggregation, ldpc, stbc, cbw40;	/* HT, as HT-SIG says */
	uint8_t ht_sig_ok;	/* HT-SIG's CRC held: the six fields above are HT-SIG's */
	uint16_t rate_500k;	/* DSSS or L-SIG rate, in units of 500 kbit/s */
	uint16_t l_length;	/* L-SIG LENGTH (OFDM family) */
	uint32_t length;	/* PSDU octets announced */
	int64_t start;		/* sample of the channel stream at which the PPDU begins */
	int64_t psdu_start;	/* ... at which the PSDU's first symbol begins */
	int64_t end;		/* ... one past the PPDU's last */
	float power;		/* mean |x|^2 over the preamble, in the stream's units */
	float snr_db;		/* as the preamble shows it */
	float cfo_hz;		/* the transmitter's carrier against ours */
};

/* Called for every PPDU whose header was read. psdu: `length` octets, FCS included and not
 * judged, or NULL when p->why says why not. */
typedef void (*wifi_ppdu_fn)(void *ctx, const struct wifi_ppdu *p, const uint8_t *psdu);

/* Asked of a PSDU once its first WIFI_PEEK octets are read and before any more of it is: 0 to
 * read the rest, or why not (WIFI_WHY_SHED, WIFI_WHY_UNWANTED), and the PPDU is then reported
 * without its PSDU and its samples are passed over. The octets are as received: nothing has
 * checked them, the FCS comes with the rest. A PSDU short enough to have been read whole by
 * then is not asked about. ctx: as for wifi_ppdu_fn. */
typedef int (*wifi_peek_fn)(void *ctx, const struct wifi_ppdu *p, const uint8_t *head);
/* Asked right after PLCP/HT-SIG headers and before any PSDU symbols are demodulated: 0 to continue,
 * or why not (WIFI_WHY_SHED, WIFI_WHY_UNWANTED) to skip the entire PSDU (e.g. A-MPDUs or <28-byte
 * control frames when only management frames are wanted). */
typedef int (*wifi_hdr_peek_fn)(void *ctx, const struct wifi_ppdu *p);

struct wifi_cfg {
	double carrier_hz;	/* the channel's centre: carrier and symbol clock share one crystal,
				 * so the carrier offset also says how far the symbol clock is off */
	wifi_peek_fn peek;	/* NULL: every PSDU is read to its end */
	wifi_hdr_peek_fn header_peek;	/* NULL: no pre-PSDU header-only short-circuit */
};

/* ---- a channel stream ------------------------------------------------------------------------ */

/* Samples [base, end) are held; a consumer asks for a window and lets go of what lies before
 * `keep`. The source produces the next samples on demand and may be told to pass over some. */
struct cstream {
	cf *buf;
	int cap;
	int64_t base, end, keep;
	int64_t search_end;	/* no preamble is looked for from here on (0: to the stream's end); a
				 * PPDU that began before it is still read to its own end */
	int eof;
	int (*fill)(void *ctx, cf *dst, int max);	/* samples produced; 0: no more */
	void (*skip)(void *ctx, int64_t count);		/* pass over `count` samples (may be NULL) */
	void *ctx;
};

/* Samples [from, from + n) of the stream, or NULL when it ends before from + n. n <= cap / 2,
 * and what a consumer may come back to lies at most cap / 2 behind the windows it asks for. */
static inline const cf *cs_window(struct cstream *s, int64_t from, int n)
{
	if (from < s->base || n > s->cap / 2)
		return NULL;
	for (;;) {
		int64_t have = s->end - s->base, want;
		int got;

		if (s->end >= from + n)
			return s->buf + (from - s->base);
		if (s->eof)
			return NULL;
		if (s->end < from && s->keep >= s->end) {
			/* a gap nobody wants: passed over by the source, or produced and dropped */
			if (s->skip) {
				s->skip(s->ctx, from - s->end);
				s->end = from;
			}
			s->base = s->end;
			have = 0;
		} else if (from + n - s->base > s->cap) {
			int64_t lowest = s->keep < from ? s->keep : from;
			int64_t drop = lowest - s->base, need = from + n - s->cap - s->base;

			if (drop < need)
				drop = need;
			if (drop > have)
				drop = have;
			memmove(s->buf, s->buf + drop, (size_t)(have - drop) * sizeof(cf));
			s->base += drop;
			have -= drop;
		}
		/* no further ahead than asked, and a little: what is passed over is then not made */
		want = from + n - s->end + 16;
		if (want > s->cap - have)
			want = s->cap - have;
		got = s->fill(s->ctx, s->buf + have, (int)want);
		if (got <= 0) {
			s->eof = 1;
			return NULL;
		}
		s->end += got;
	}
}

/* Nothing before `upto` will be asked for again. */
static inline void cs_release(struct cstream *s, int64_t upto)
{
	if (upto > s->keep)
		s->keep = upto;
}

/* ---- the receivers --------------------------------------------------------------------------- */

struct wifi_rx;

struct wifi_rx *wifi_rx_new(void);
void wifi_rx_free(struct wifi_rx *rx);

/* Look for a PPDU from sample `from` on. One whose header is read is reported through `fn`, and
 * the sample to look on from is returned: past that PPDU, or past what only looked like one.
 * -1: the stream ended.
 */
int64_t wifi_receive(struct wifi_rx *rx, struct cstream *s, int64_t from, const struct wifi_cfg *cfg,
		     wifi_ppdu_fn fn, void *ctx);

/* What the search hands the two receivers (phy.c). Each returns the sample to look on from, or
 * -1 when the stream ended inside the PPDU. */
struct ofdm;
struct dsss;
struct ofdm *ofdm_new(void);
void ofdm_free(struct ofdm *o);
/* plateau: the first sample of the short training field's periodic part as the search found it;
 * acorr: its lag-16 autocorrelation, sum of x[n] conj(x[n + 16]). */
int64_t ofdm_receive(struct ofdm *o, struct cstream *s, int64_t plateau, cf acorr,
		     const struct wifi_cfg *cfg, wifi_ppdu_fn fn, void *ctx);
struct dsss *dsss_new(void);
void dsss_free(struct dsss *d);
/* symbol: where a Barker symbol begins, to a fraction of a sample. */
int64_t dsss_receive(struct dsss *d, struct cstream *s, double symbol, const struct wifi_cfg *cfg,
		     wifi_ppdu_fn fn, void *ctx);

/* ---- check sequences (crc.c) ------------------------------------------------------------------ */

/* The FCS of an MPDU (CRC-32 as IEEE 802.3): of all but its last four octets, to compare with
 * them least significant octet first. */
uint32_t wifi_crc32(const uint8_t *data, size_t len);
/* 1 if the frame's last four octets are the FCS of the rest. */
int wifi_fcs_ok(const uint8_t *frame, size_t len);
/* The DSSS PLCP header's CRC-16 over `nbits` bits (one per octet, in transmit order): the 16 bits
 * that follow them on the air, as a number whose bit 15 is sent first. */
uint16_t wifi_crc16_plcp(const uint8_t *bits, int nbits);
/* HT-SIG's and the A-MPDU delimiter's CRC-8 over `nbits` bits: bit 7 of the result is c7, sent
 * first. */
uint8_t wifi_crc8(const uint8_t *bits, int nbits);

#endif
