// SPDX-License-Identifier: MIT
/* What leaves the sniffer (capture.h): a radiotap or PPI header before every frame, in pcapng
 * blocks or classic pcap records. The formats and the headers are written out here from their
 * specifications (radiotap.org; draft-ietf-opsawg-pcapng; the libpcap file format; CACE's
 * "PPI header format" 1.0.7 and "PPI-GEOLOCATION" 1.2.1) and held to Wireshark's reading of
 * them by tests/test_sniffer_wideband.py and tests/test_sniffer_gps.py.
 *
 * Where a frame was received has two forms (capture.h), and a packet may carry both:
 *
 *   PPI's GPS field (type 30002), in the order of its bits: flags, latitude, longitude,
 *   altitude, the fix's time in seconds and nanoseconds, the horizontal and vertical error.
 *
 *   Kismet's pcapng option (kismetwireless.net/docs/dev/pcapng_gps): a custom option that may
 *   be copied (code 2989) under Kismet's enterprise number 55922, which holds a header of
 *   eight octets (the letter G, version 1, the length of what follows, the fields that are
 *   there) and then, in the order of their bits: longitude, latitude, altitude, the fix's time
 *   in seconds and nanoseconds, the horizontal and vertical error. Longitude comes first here
 *   and latitude first in PPI.
 *
 * Both write an angle as degrees times 10^7 plus 180 times 10^7 ("fixed 3.7") and a height as
 * metres times 10^4 plus 180000 times 10^4 ("fixed 6.4"); PPI writes an error in metres times
 * 10^6 ("fixed 3.6") and Kismet's option as a height.
 */
#include <math.h>
#include <string.h>

#include "capture.h"

/* radiotap present bits */
#define RT_TSFT 0
#define RT_FLAGS 1
#define RT_RATE 2
#define RT_CHANNEL 3
#define RT_DBM_ANTSIGNAL 5
#define RT_DBM_ANTNOISE 6
#define RT_ANTENNA 11
#define RT_DB_ANTSIGNAL 12
#define RT_DB_ANTNOISE 13
#define RT_MCS 19
#define RT_AMPDU 20
#define RT_TIMESTAMP 22
#define RT_ZERO_LEN_PSDU 26

#define RT_F_SHORTPRE 0x02
#define RT_F_FCS 0x10
#define RT_F_BADFCS 0x40
#define RT_CHAN_CCK 0x0020
#define RT_CHAN_OFDM 0x0040
#define RT_CHAN_2GHZ 0x0080
#define RT_CHAN_5GHZ 0x0100

static uint16_t rt_band_flag(double freq_hz)
{
	return freq_hz >= 4900e6 ? RT_CHAN_5GHZ : RT_CHAN_2GHZ;
}

static void le16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void le32(uint8_t *p, uint32_t v)
{
	le16(p, v);
	le16(p + 2, v >> 16);
}

static void le64(uint8_t *p, uint64_t v)
{
	le32(p, (uint32_t)v);
	le32(p + 4, (uint32_t)(v >> 32));
}

static size_t align(uint8_t *out, size_t at, size_t to)
{
	while (at % to)
		out[at++] = 0;
	return at;
}

#define PPI_DLT_IEEE802_11 105
#define PPI_FIELD_COMMON 2
#define PPI_FIELD_11N_MAC_PHY 4
#define PPI_FIELD_GPS 30002
#define PPI_COMMON_FCS 0x0001u
#define PPI_COMMON_BAD_FCS 0x0004u
#define PPI_11N_SHORT_GI 0x00000004u
#define PPI_GPS_VERSION 2
/* a fix's fields: the same bits in PPI's GPS field and in Kismet's option, but for the first
 * three, where each has its own order */
#define GEO_PPI_FLAGS 0x0001u
#define GEO_PPI_LAT 0x0002u
#define GEO_PPI_LON 0x0004u
#define GEO_KISMET_LON 0x0002u
#define GEO_KISMET_LAT 0x0004u
#define GEO_ALT 0x0008u
#define GEO_TIME 0x0020u
#define GEO_FRACTIME 0x0040u
#define GEO_EPH 0x0080u
#define GEO_EPV 0x0100u
#define PPI_GPS_FIX 0x0002u
#define PPI_GPS_DIFFERENTIAL 0x0004u
#define PCAPNG_CUSTOM_BINARY 2989	/* an option of somebody's own, which may be copied */
#define KISMET_PEN 55922u

static uint32_t fixed3_7(double degrees)
{
	return (uint32_t)(llround(degrees * 1e7) + 1800000000ll);
}

static uint32_t fixed6_4(double metres)
{
	if (metres > 180000.0)
		metres = 180000.0;
	if (metres < -180000.0)
		metres = -180000.0;
	return (uint32_t)(llround(metres * 1e4) + 1800000000ll);
}

static uint32_t fixed3_6(double v)
{
	return (uint32_t)llround((v < 0 ? 0 : v > 999.999999 ? 999.999999 : v) * 1e6);
}

static int8_t dbm(float v)
{
	return (int8_t)(v > 127 ? 127 : v < -127 ? -127 : lrintf(v));	/* -128 is PPI's "not known" */
}

static uint8_t db(float v)
{
	return (uint8_t)(v > 255 ? 255 : v < 0 ? 0 : lrintf(v));
}

static size_t radiotap_build(uint8_t *out, const struct cap_meta *m)
{
	const struct wifi_ppdu *p = m->p;
	int ht = p->format == WIFI_FMT_HT_MF && p->ht_sig_ok;
	uint32_t present = 1u << RT_TSFT | 1u << RT_FLAGS | 1u << RT_CHANNEL | 1u << RT_ANTENNA |
			   1u << RT_DB_ANTSIGNAL | 1u << RT_DB_ANTNOISE | 1u << RT_TIMESTAMP;
	uint8_t flags = 0;
	size_t at = 8;

	if (!ht && p->rate_500k)
		present |= 1u << RT_RATE;
	if (m->have_dbm)
		present |= 1u << RT_DBM_ANTSIGNAL | 1u << RT_DBM_ANTNOISE;
	if (ht)
		present |= 1u << RT_MCS;
	if (m->ampdu)
		present |= 1u << RT_AMPDU;
	if (m->zero_len)
		present |= 1u << RT_ZERO_LEN_PSDU;
	else
		flags |= RT_F_FCS | (m->fcs_bad ? RT_F_BADFCS : 0);
	if (p->short_preamble)
		flags |= RT_F_SHORTPRE;

	/* Fields in the order of their bits, each on its own alignment from the header's start. */
	le64(out + at, (m->t_mpdu_ns + 500) / 1000);	/* TSFT: microseconds, the MPDU's first bit */
	at += 8;
	out[at++] = flags;
	if (present & 1u << RT_RATE)
		out[at++] = (uint8_t)p->rate_500k;
	at = align(out, at, 2);
	le16(out + at, (uint32_t)lrint(m->freq_hz / 1e6));
	le16(out + at + 2, rt_band_flag(m->freq_hz) | (p->format == WIFI_FMT_DSSS ? RT_CHAN_CCK : RT_CHAN_OFDM));
	at += 4;
	if (m->have_dbm) {
		out[at++] = (uint8_t)dbm(m->sig_dbm);
		out[at++] = (uint8_t)dbm(m->noise_dbm);
	}
	out[at++] = 0;					/* antenna: the stream's one receive path */
	out[at++] = db(m->sig_dbfs + CAP_DB_REFERENCE);
	out[at++] = db(m->noise_dbfs + CAP_DB_REFERENCE);
	if (ht) {
		out[at++] = 0x01 | 0x02 | 0x04 | 0x08 | 0x10 | 0x20;	/* known: bandwidth, index, guard
									 * interval, format, coding, STBC */
		out[at++] = (uint8_t)((p->cbw40 ? 1 : 0) | (p->short_gi ? 0x04 : 0) | (p->ldpc ? 0x10 : 0) |
				      (p->stbc & 3) << 5);
		out[at++] = p->mcs;
	}
	if (m->ampdu) {
		at = align(out, at, 4);
		le32(out + at, m->ampdu_ref);
		/* the last subframe is known; whether this is it; delimiter CRC value is known, and whether it had an error */
		le16(out + at + 4, 0x0004u | (m->ampdu_last ? 0x0008u : 0) | 0x0020u | (m->delim_crc_ok ? 0 : 0x0010u));
		out[at + 6] = m->delim_crc;
		out[at + 7] = 0;
		at += 8;
	}
	at = align(out, at, 8);
	le64(out + at, m->t_ns);			/* nanoseconds, at the start of the PPDU */
	le16(out + at + 8, 50);				/* to a sample of the channel stream */
	out[at + 10] = 0x02 | 0x01 << 4;		/* unit: ns; taken where the preamble begins */
	out[at + 11] = 0x02;				/* the accuracy is given */
	at += 12;
	if (m->zero_len)
		out[at++] = 1;				/* a PPDU whose data was not captured */
	out[0] = 0;
	out[1] = 0;
	le16(out + 2, (uint32_t)at);
	le32(out + 4, present);
	return at;
}

/* The fix's fields behind the first three, which are the same in both forms but for how an
 * error is written; the bits of those that are there. */
static uint32_t fix_rest(uint8_t *out, size_t *at, const struct gps_fix *f, int kismet)
{
	uint32_t present = 0;

	if (f->dims > 2) {
		le32(out + *at, fixed6_4(f->alt_m));
		*at += 4;
		present |= GEO_ALT;
	}
	if (f->utc_ns) {
		le32(out + *at, (uint32_t)(f->utc_ns / 1000000000ull));
		le32(out + *at + 4, (uint32_t)(f->utc_ns % 1000000000ull));
		*at += 8;
		present |= GEO_TIME | GEO_FRACTIME;
	}
	if (f->eph_m >= 0) {
		le32(out + *at, kismet ? fixed6_4(f->eph_m) : fixed3_6(f->eph_m));
		*at += 4;
		present |= GEO_EPH;
	}
	if (f->epv_m >= 0) {
		le32(out + *at, kismet ? fixed6_4(f->epv_m) : fixed3_6(f->epv_m));
		*at += 4;
		present |= GEO_EPV;
	}
	return present;
}

/* The rate of an HT frame of one stream in 20 MHz, in units of 500 kbit/s (PPI has a field for
 * a rate and none for what radiotap says of HT). */
static uint32_t ht_rate_500k(const struct wifi_ppdu *p)
{
	static const uint8_t long_gi[8] = { 13, 26, 39, 52, 78, 104, 117, 130 };

	if (p->mcs > 7 || p->cbw40)
		return 0;
	return p->short_gi ? (uint32_t)lrint(long_gi[p->mcs] * 10.0 / 9.0) : long_gi[p->mcs];
}

static size_t ppi_field(uint8_t *out, uint32_t type, size_t len)
{
	le16(out, type);
	le16(out + 2, (uint32_t)len);
	return 4;
}

static size_t ppi_build(uint8_t *out, const struct cap_meta *m)
{
	const struct wifi_ppdu *p = m->p;
	int ht = p->format == WIFI_FMT_HT_MF && p->ht_sig_ok;
	uint8_t sig = (uint8_t)(m->have_dbm ? dbm(m->sig_dbm) : -128);
	uint8_t noise = (uint8_t)(m->have_dbm ? dbm(m->noise_dbm) : -128);
	size_t at = 8;

	/* 802.11-Common: what every 802.11 frame has */
	at += ppi_field(out + at, PPI_FIELD_COMMON, 20);
	le64(out + at, (m->t_mpdu_ns + 500) / 1000);	/* TSF timer: microseconds, the MPDU's first bit */
	le16(out + at + 8, PPI_COMMON_FCS | (m->fcs_bad ? PPI_COMMON_BAD_FCS : 0));
	le16(out + at + 10, ht ? ht_rate_500k(p) : p->rate_500k);
	le16(out + at + 12, (uint32_t)lrint(m->freq_hz / 1e6));
	le16(out + at + 14, rt_band_flag(m->freq_hz) | (p->format == WIFI_FMT_DSSS ? RT_CHAN_CCK : RT_CHAN_OFDM));
	out[at + 16] = 0;				/* no hop set, no hop pattern */
	out[at + 17] = 0;
	out[at + 18] = sig;
	out[at + 19] = noise;
	at += 20;
	if (ht) {
		/* 802.11n MAC+PHY: the index and the guard interval. An MPDU out of an aggregate is
		 * given as the frame it is and not marked as part of one: a reader of PPI takes
		 * what is so marked for the aggregate itself, delimiters and all. */
		at += ppi_field(out + at, PPI_FIELD_11N_MAC_PHY, 48);
		memset(out + at, 0, 48);
		le32(out + at, p->short_gi ? PPI_11N_SHORT_GI : 0);
		out[at + 9] = p->mcs;
		out[at + 10] = 1;			/* one spatial stream */
		memset(out + at + 11, 255, 9);		/* no RSSI, combined or by antenna */
		out[at + 24] = sig;			/* the stream's one receive path */
		out[at + 25] = noise;
		memset(out + at + 26, 0x80, 6);		/* and no other */
		at += 48;
	}
	if (m->fix) {
		const struct gps_fix *f = m->fix;
		size_t tag = at + ppi_field(out + at, PPI_FIELD_GPS, 0), data = tag + 8;
		uint32_t present = GEO_PPI_FLAGS | GEO_PPI_LAT | GEO_PPI_LON;

		le32(out + data, PPI_GPS_FIX | (f->differential ? PPI_GPS_DIFFERENTIAL : 0));
		le32(out + data + 4, fixed3_7(f->lat));
		le32(out + data + 8, fixed3_7(f->lon));
		data += 12;
		present |= fix_rest(out, &data, f, 0);
		out[tag] = PPI_GPS_VERSION;
		out[tag + 1] = 0;
		le16(out + tag + 2, (uint32_t)(data - tag));	/* the tag's own header counts */
		le32(out + tag + 4, present);
		le16(out + at + 2, (uint32_t)(data - tag));
		at = data;
	}
	out[0] = 0;					/* version */
	out[1] = 0;					/* fields are not aligned */
	le16(out + 2, (uint32_t)at);
	le32(out + 4, PPI_DLT_IEEE802_11);
	return at;
}

size_t capture_header(uint8_t *out, int header, const struct cap_meta *m)
{
	return header == CAP_HEADER_PPI ? ppi_build(out, m) : radiotap_build(out, m);
}

static size_t option(uint8_t *out, uint32_t code, const void *value, size_t len)
{
	size_t at = 4;

	le16(out, code);
	le16(out + 2, (uint32_t)len);
	memcpy(out + at, value, len);
	at += len;
	while (at % 4)
		out[at++] = 0;
	return at;
}

static size_t block_end(uint8_t *out, uint32_t type, size_t at)
{
	le32(out, type);
	le32(out + 4, (uint32_t)at + 4);
	le32(out + at, (uint32_t)at + 4);
	return at + 4;
}

/* Where the packet was received, as Kismet's option. */
static size_t fix_option(uint8_t *out, const struct gps_fix *f)
{
	uint8_t value[48];
	size_t at = 12;
	uint32_t present = GEO_KISMET_LON | GEO_KISMET_LAT;

	le32(value + at, fixed3_7(f->lon));
	le32(value + at + 4, fixed3_7(f->lat));
	at += 8;
	present |= fix_rest(value, &at, f, 1);
	le32(value, KISMET_PEN);
	value[4] = 0x47;
	value[5] = 1;
	le16(value + 6, (uint32_t)(at - 12));
	le32(value + 8, present);
	return option(out, PCAPNG_CUSTOM_BINARY, value, at);
}

size_t capture_preamble(uint8_t *out, int format, int header)
{
	const uint32_t linktype = header == CAP_HEADER_PPI ? 192 : 127;	/* LINKTYPE_PPI, _IEEE802_11_RADIOTAP */
	static const char app[] = "w1700k-sniffd", name[] = "w1700k-2g4";
	static const char what[] = "W1700K software 802.11 receiver, 2.4 GHz, every channel captured at once";
	const uint8_t tsresol = 9;
	size_t at, idb;

	if (format == CAP_PCAP) {
		le32(out, 0xa1b23c4du);			/* nanosecond timestamps */
		le16(out + 4, 2);
		le16(out + 6, 4);
		le32(out + 8, 0);
		le32(out + 12, 0);
		le32(out + 16, CAP_SNAPLEN);
		le32(out + 20, linktype);
		return 24;
	}
	le32(out + 8, 0x1a2b3c4du);
	le16(out + 12, 1);
	le16(out + 14, 0);
	le64(out + 16, ~0ull);				/* a section of unknown length */
	at = 24 + option(out + 24, 4, app, sizeof(app) - 1);	/* shb_userappl */
	le32(out + at, 0);
	at = block_end(out, 0x0a0d0d0au, at + 4);
	idb = at;
	le16(out + idb + 8, linktype);
	le16(out + idb + 10, 0);
	le32(out + idb + 12, CAP_SNAPLEN);
	at = idb + 16;
	at += option(out + at, 2, name, sizeof(name) - 1);	/* if_name */
	at += option(out + at, 3, what, sizeof(what) - 1);	/* if_description */
	at += option(out + at, 9, &tsresol, 1);			/* if_tsresol: 10^-9 s */
	le32(out + at, 0);
	return idb + block_end(out + idb, 1, at + 4 - idb);
}

size_t capture_record(uint8_t *out, int format, uint64_t t_ns, const uint8_t *header, size_t header_len,
		      const uint8_t *frame, size_t frame_len, uint64_t dropped, const struct gps_fix *fix)
{
	size_t len = header_len + frame_len, at;

	if (format == CAP_PCAP) {
		le32(out, (uint32_t)(t_ns / 1000000000u));
		le32(out + 4, (uint32_t)(t_ns % 1000000000u));
		le32(out + 8, (uint32_t)len);
		le32(out + 12, (uint32_t)len);
		memcpy(out + 16, header, header_len);
		if (frame_len)
			memcpy(out + 16 + header_len, frame, frame_len);
		return 16 + len;
	}
	le32(out + 8, 0);				/* the one interface */
	le32(out + 12, (uint32_t)(t_ns >> 32));
	le32(out + 16, (uint32_t)t_ns);
	le32(out + 20, (uint32_t)len);
	le32(out + 24, (uint32_t)len);
	memcpy(out + 28, header, header_len);
	if (frame_len)
		memcpy(out + 28 + header_len, frame, frame_len);
	at = align(out, 28 + len, 4);
	if (dropped) {
		uint8_t count[8];

		le64(count, dropped);
		at += option(out + at, 4, count, 8);	/* epb_dropcount: lost since the packet before */
	}
	if (fix)
		at += fix_option(out + at, fix);
	if (dropped || fix) {
		le32(out + at, 0);			/* opt_endofopt */
		at += 4;
	}
	return block_end(out, 6, at);
}

size_t capture_stats(uint8_t *out, int format, uint64_t t_ns, uint64_t received, uint64_t dropped)
{
	uint8_t count[8];
	size_t at = 20;

	if (format == CAP_PCAP)
		return 0;				/* classic pcap has nowhere to say it */
	le32(out + 8, 0);
	le32(out + 12, (uint32_t)(t_ns >> 32));
	le32(out + 16, (uint32_t)t_ns);
	le64(count, received);
	at += option(out + at, 4, count, 8);		/* isb_ifrecv */
	le64(count, dropped);
	at += option(out + at, 5, count, 8);		/* isb_ifdrop */
	le32(out + at, 0);
	return block_end(out, 5, at + 4);
}
