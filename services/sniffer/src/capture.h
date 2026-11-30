/* SPDX-License-Identifier: MIT */
/* The sniffer's output: received frames behind a header that says how each was received, as a
 * pcapng stream (the default) or classic pcap.
 *
 * The header is the per-packet information header, PPI (link type 192, LINKTYPE_PPI), or on
 * request radiotap (link type 127, LINKTYPE_IEEE802_11_RADIOTAP), which says more of a frame
 * and has no field for where it was received.
 *
 * Levels. The receiver is not calibrated: what it knows of a frame is its power against the
 * converter's full scale, and its ratio to the noise in its channel. radiotap has fields for
 * exactly that, "dB antenna signal" and "dB antenna noise", against a fixed reference of the
 * sender's choosing: here full scale less CAP_DB_REFERENCE dB, so that both fit a byte and
 * their difference is the signal-to-noise ratio. Readers want dBm, and PPI has dBm fields
 * alone. So a level in dBm is said as well, in either header, where there is a way to (sniff.h):
 * measured, with a calibration, or estimated, as the frame's ratio to the noise over what the
 * receiver's own noise is taken to be. Without either the dBm fields are left out of radiotap
 * and say "not known" (-128) in PPI.
 *
 * A PPDU the receiver recognised but did not demodulate (more spatial streams than its one
 * receive path, LDPC, VHT, HE, EHT, or one passed over while it was behind) is a record of a
 * radiotap header alone, marked "0-length PSDU: data not captured". PPI has no such record.
 *
 * Where the frame was received (gps.h), when the unit's receiver has a fix, in every form the
 * stream has a place for:
 *
 *   PPI        the GPS field of its geolocation tags, which Wireshark and Kismet read
 *   pcapng     an option of the packet's block, in the form Kismet writes into its own
 *              captures (capture.c): beside either header
 *
 * so PPI in pcapng says it twice, radiotap in pcapng once, PPI in classic pcap once, and
 * radiotap in classic pcap, which has neither place, not at all.
 */
#ifndef SNIFFER_CAPTURE_H
#define SNIFFER_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

#include "gps.h"
#include "wifi.h"

#define CAP_PCAPNG 0
#define CAP_PCAP 1
#define CAP_HEADER_RADIOTAP 0
#define CAP_HEADER_PPI 1
#define CAP_SNAPLEN 262144u
#define CAP_DB_REFERENCE 128.0f
#define CAP_HEADER_MAX 160		/* radiotap is 64 at the most, PPI 128 */
#define CAP_BLOCK_MAX (WIFI_PSDU_MAX + CAP_HEADER_MAX + 128)
#define CAP_PREAMBLE_MAX 256

struct cap_meta {
	const struct wifi_ppdu *p;
	uint64_t t_ns, t_mpdu_ns;	/* where the PPDU begins, and its PSDU: nanoseconds since 1970 */
	double freq_hz;			/* the channel's centre */
	float sig_dbfs, noise_dbfs;	/* the frame's level in its channel and that channel's noise, against
					 * the converter's full scale */
	int have_dbm;			/* and in dBm, where there is a way to say so: */
	float sig_dbm, noise_dbm;
	int fcs_bad, zero_len;
	int ampdu, ampdu_last, delim_crc_ok;
	uint32_t ampdu_ref;
	uint8_t delim_crc;
	const struct gps_fix *fix;	/* where it was received; NULL: not known */
};

/* The header for a frame, radiotap or PPI (CAP_HEADER_*); its length (at most CAP_HEADER_MAX). */
size_t capture_header(uint8_t *out, int header, const struct cap_meta *m);
/* What a stream begins with: pcapng's section header and interface description, or pcap's file
 * header. At most CAP_PREAMBLE_MAX. */
size_t capture_preamble(uint8_t *out, int format, int header);
/* One packet: an enhanced packet block (with the count of what was dropped before it, if any,
 * and with `fix`, if not NULL, as an option) or a pcap record. At most CAP_BLOCK_MAX. */
size_t capture_record(uint8_t *out, int format, uint64_t t_ns, const uint8_t *header, size_t header_len,
		      const uint8_t *frame, size_t frame_len, uint64_t dropped, const struct gps_fix *fix);
/* pcapng's interface statistics block: frames delivered and dropped so far. 0 for pcap. */
size_t capture_stats(uint8_t *out, int format, uint64_t t_ns, uint64_t received, uint64_t dropped);

#endif
