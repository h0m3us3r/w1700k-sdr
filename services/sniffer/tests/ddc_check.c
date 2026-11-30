// SPDX-License-Identifier: MIT
/* ddc_check FILE OUT RATE_MSPS LO_HZ CHANNEL FIRST LAST DC_I DC_Q STEP...
 *
 * The down-converter (sniffer/src/ddc.c) over a recording of sample words: the channel stream
 * of CHANNEL from the capture's sample FIRST to LAST, read as the STEPs say (N: N samples of the
 * stream, written to OUT as complex float32; -N: N passed over), and a line of JSON with what
 * it took: the capture's sample the stream begins at, how many samples each reading step got,
 * and how many samples of the capture were converted. For tests/test_sniffer_parts.py.
 */
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>

#include "front.h"

int main(int argc, char **argv)
{
	const uint32_t slots = 1536;
	struct ring_view view = { 0 };
	struct stat sb;
	struct ddc *d;
	uint64_t n, completed;
	uint32_t *ctrl, *words;
	FILE *f, *out;
	double fs, lo;
	cf *buf;

	if (argc < 10)
		return 2;
	f = fopen(argv[1], "rb");
	out = fopen(argv[2], "wb");
	if (!f || !out || fstat(fileno(f), &sb))
		return 2;
	fs = atof(argv[3]) * 1e6;
	lo = atof(argv[4]);
	n = (uint64_t)sb.st_size / SLICE_BYTES;
	words = malloc((size_t)(n ? n : 1) * SLICE_BYTES);
	ctrl = malloc((size_t)(n + slots + 65) * sizeof(*ctrl));
	buf = malloc((1u << 16) * sizeof(*buf));
	if (!n || !words || !ctrl || !buf || fread(words, SLICE_BYTES, (size_t)n, f) != n)
		return 2;
	for (uint64_t i = 0; i < n + slots + 65; i++)
		ctrl[i] = (uint32_t)SLICE_BYTES << 16;
	completed = n;
	view.completed = &completed;
	view.ctrl = ctrl;
	view.slices = (const uint8_t *)words;
	view.n_slices = (uint32_t)(n + slots + 65);
	view.slots = slots;
	view.final = 1;
	d = ddc_new(&view, fs, lo);
	if (!d)
		return 2;
	ddc_start(d, atoi(argv[5]), atoll(argv[6]), atoll(argv[7]), (float)atof(argv[8]), (float)atof(argv[9]));
	printf("{\"begins\":%lld,\"stream_of_first\":%lld,\"got\":[", (long long)ddc_input_of(d, 0),
	       (long long)ddc_stream_of(d, atoll(argv[6])));
	for (int i = 10, said = 0; i < argc; i++) {
		long step = atol(argv[i]), got = 0;

		if (step < 0) {
			ddc_skip(d, -step);
			continue;
		}
		while (got < step) {
			int want = step - got > (1 << 16) ? (1 << 16) : (int)(step - got);
			int made = ddc_fill(d, buf, want);

			if (!made)
				break;
			fwrite(buf, sizeof(*buf), (size_t)made, out);
			got += made;
		}
		printf("%s%ld", said++ ? "," : "", got);
	}
	printf("],\"converted\":%lld,\"lapped\":%d}\n", (long long)ddc_converted(d), ddc_lapped(d));
	fclose(out);
	fclose(f);
	ddc_free(d);
	free(words);
	free(ctrl);
	free(buf);
	return 0;
}
