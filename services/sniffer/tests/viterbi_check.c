// SPDX-License-Identifier: MIT
/* viterbi_check: on stdin, lines "END_STATE SOFT SOFT ..." (2 soft values a bit, -127..127); on
 * stdout the decoded bits of each. `viterbi_check encode` reads lines of 0s and 1s and prints
 * the coded bits. For tests/test_sniffer_phy.py. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "viterbi.h"

int main(int argc, char **argv)
{
	static char line[1 << 20];
	static int8_t soft[1 << 17];
	static uint8_t bits[1 << 16], coded[1 << 17];
	struct viterbi *v = viterbi_new(1 << 16);

	while (v && fgets(line, sizeof(line), stdin)) {
		char *tok = strtok(line, " \n");
		int n = 0, end;

		if (!tok)
			continue;
		if (argc > 1 && !strcmp(argv[1], "encode")) {
			for (n = 0; tok[n] == '0' || tok[n] == '1'; n++)
				bits[n] = (uint8_t)(tok[n] - '0');
			viterbi_encode(bits, n, coded);
			for (int i = 0; i < 2 * n; i++)
				putchar('0' + coded[i]);
			putchar('\n');
			continue;
		}
		end = atoi(tok);
		while ((tok = strtok(NULL, " \n")) && n < (1 << 17))
			soft[n++] = (int8_t)atoi(tok);
		if (viterbi_decode(v, soft, n / 2, bits, end))
			return 1;
		for (int i = 0; i < n / 2; i++)
			putchar('0' + bits[i]);
		putchar('\n');
	}
	viterbi_free(v);
	return 0;
}
