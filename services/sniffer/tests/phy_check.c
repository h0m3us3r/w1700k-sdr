// SPDX-License-Identifier: MIT
/* phy_check FILE [--carrier HZ] [--peek] [--chunk N]
 *
 * The receiver (sniffer/src/wifi.h) over one channel recorded at 20 Msps, complex float32:
 * a line of JSON for every PPDU whose header it read. For tests/test_sniffer_phy.py.
 *
 * --peek: the receiver is asked about every PSDU as the sniffer asks it when only management
 * frames are wanted, and the line says what it was shown ("head", null for a PSDU it read
 * without asking).
 */
#include <stdio.h>
#include <stdlib.h>

#include "wifi.h"

struct source {
	FILE *f;
	int chunk;
};

static int fill(void *ctx, cf *dst, int max)
{
	struct source *src = ctx;

	if (max > src->chunk)
		max = src->chunk;
	return (int)fread(dst, sizeof(cf), (size_t)max, src->f);
}

static uint8_t shown[WIFI_PEEK];
static int was_shown;

/* The sniffer's own rule (sniff.c, management()): version 0 and type 0 in frame control's first
 * octet, and not an A-MPDU, whose octets begin with a delimiter. */
static int peek(void *ctx, const struct wifi_ppdu *p, const uint8_t *head)
{
	(void)ctx;
	memcpy(shown, head, WIFI_PEEK);
	was_shown = 1;
	return !(p->format == WIFI_FMT_HT_MF && p->aggregation) && (head[0] & 0x0f) == 0 ? 0 : WIFI_WHY_UNWANTED;
}

static void report(void *ctx, const struct wifi_ppdu *p, const uint8_t *psdu)
{
	(void)ctx;
	printf("{\"format\":%d,\"why\":%d,\"short_preamble\":%d,\"rate_500k\":%d,\"mcs\":%d,\"short_gi\":%d,"
	       "\"aggregation\":%d,\"ldpc\":%d,\"stbc\":%d,\"cbw40\":%d,\"ht_sig_ok\":%d,\"l_length\":%d,"
	       "\"length\":%u,\"start\":%lld,\"psdu_start\":%lld,\"end\":%lld,\"power\":%.6g,\"snr_db\":%.2f,"
	       "\"cfo_hz\":%.1f,\"fcs\":%s,\"psdu\":\"",
	       p->format, p->why, p->short_preamble, p->rate_500k, p->mcs, p->short_gi, p->aggregation,
	       p->ldpc, p->stbc, p->cbw40, p->ht_sig_ok, p->l_length, p->length, (long long)p->start,
	       (long long)p->psdu_start, (long long)p->end, (double)p->power, (double)p->snr_db,
	       (double)p->cfo_hz, psdu && wifi_fcs_ok(psdu, p->length) ? "true" : "false");
	for (uint32_t i = 0; psdu && i < p->length; i++)
		printf("%02x", psdu[i]);
	printf("\",\"head\":");
	if (was_shown) {
		printf("\"");
		for (int i = 0; i < WIFI_PEEK; i++)
			printf("%02x", shown[i]);
		printf("\"");
	} else {
		printf("null");
	}
	printf("}\n");
	was_shown = 0;
}

int main(int argc, char **argv)
{
	struct wifi_cfg cfg = { .carrier_hz = 2437e6 };
	struct source src = { .chunk = 1 << 30 };
	struct cstream s = { .cap = 1 << 16, .fill = fill, .ctx = &src };
	struct wifi_rx *rx = wifi_rx_new();
	int64_t at = 0;

	if (argc < 2 || !rx)
		return 2;
	if (!strcmp(argv[1], "--crc") && argc == 4) {
		/* --crc 32 HEX | --crc 16 BITS | --crc 8 BITS: a check sequence of the argument */
		uint8_t data[4096];
		size_t n = strlen(argv[3]);

		if (n > sizeof(data))
			return 2;
		if (!strcmp(argv[2], "32")) {
			for (size_t i = 0; i < n / 2; i++)
				sscanf(argv[3] + 2 * i, "%2hhx", &data[i]);
			printf("%08x\n", (unsigned int)wifi_crc32(data, n / 2));
		} else {
			for (size_t i = 0; i < n; i++)
				data[i] = (uint8_t)(argv[3][i] == '1');
			printf("%04x\n", !strcmp(argv[2], "16") ? (unsigned int)wifi_crc16_plcp(data, (int)n)
							       : (unsigned int)wifi_crc8(data, (int)n));
		}
		return 0;
	}
	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--carrier") && i + 1 < argc)
			cfg.carrier_hz = atof(argv[++i]);
		else if (!strcmp(argv[i], "--peek"))
			cfg.peek = peek;
		else if (!strcmp(argv[i], "--chunk") && i + 1 < argc)
			src.chunk = atoi(argv[++i]);
		else
			return 2;
	}
	src.f = fopen(argv[1], "rb");
	s.buf = malloc((size_t)s.cap * sizeof(cf));
	if (!src.f || !s.buf)
		return 2;
	while (at >= 0)
		at = wifi_receive(rx, &s, at, &cfg, report, NULL);
	fclose(src.f);
	free(s.buf);
	wifi_rx_free(rx);
	return 0;
}
