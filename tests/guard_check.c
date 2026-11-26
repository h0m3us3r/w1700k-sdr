/* SPDX-License-Identifier: MIT */
/* guard_check [state=S] OP A B C [OP A B C ...]: for each raw op of a host's program, whether the
 * guard keeps it from a locked WM (firmware/stream/guard.h, as it is): a line "denied" or "run".
 * OP is the op's name (W32, RMW32, R32, POLL, AW, ARMW, AR, APOLL, SAR, DELAY); A, B, C its
 * words in hex. Built for the host by tests/test_firmware_guard.py.
 *
 * Both of the guard's rules, as the interpreter (stream/ctl.h) applies them: ctl_denied before
 * the op runs, and ctl_die_off_denied at each A-die transaction it makes, with our WM's radio
 * state word S (radio_cmd.h RADIO_STATE_*, hex; 0 if not given, as before a bring-up and on a 677
 * board). An ARMW is a read and then a write; a SAR reads the die's synthesizer bank.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hw/adie/mt7977.h"
#include "hw/adie/sx.h"

#include "guard.h"

/* b, c: the op's second and third words (an AW's value; an ARMW's mask and bits, its write taken
 * as setting the bits, as ctl_denied takes it: the word it reads is not known here). */
static int die_off_denied(uint32_t op, uint32_t a, uint32_t b, uint32_t c, uint32_t state)
{
	switch (op) {
	case MT7996_PROBE_CTL_OP_AW:
		return ctl_die_off_denied(a, 0, b, state);
	case MT7996_PROBE_CTL_OP_ARMW:
		return ctl_die_off_denied(a, 1, 0, state) || ctl_die_off_denied(a, 0, c, state);
	case MT7996_PROBE_CTL_OP_AR:
	case MT7996_PROBE_CTL_OP_APOLL:
		return ctl_die_off_denied(a, 1, 0, state);
	case MT7996_PROBE_CTL_OP_SAR:
		return ctl_die_off_denied(MT7996_PROBE_CTL_AREG(a, MT7977_K_SX, ADIE_SX_BAND), 1, 0, state);
	}
	return 0;
}

int main(int argc, char **argv)
{
	static const struct { const char *name; uint32_t code; } ops[] = {
		{ "W32", MT7996_PROBE_CTL_OP_W32 }, { "RMW32", MT7996_PROBE_CTL_OP_RMW32 },
		{ "R32", MT7996_PROBE_CTL_OP_R32 }, { "POLL", MT7996_PROBE_CTL_OP_POLL },
		{ "AW", MT7996_PROBE_CTL_OP_AW }, { "ARMW", MT7996_PROBE_CTL_OP_ARMW },
		{ "AR", MT7996_PROBE_CTL_OP_AR }, { "APOLL", MT7996_PROBE_CTL_OP_APOLL },
		{ "SAR", MT7996_PROBE_CTL_OP_SAR }, { "DELAY", MT7996_PROBE_CTL_OP_DELAY },
	};
	uint32_t state = 0;
	int first = 1;

	if (argc > 1 && !strncmp(argv[1], "state=", 6)) {
		state = (uint32_t)strtoul(argv[1] + 6, NULL, 16);
		first = 2;
	}
	if (argc < first + 4 || (argc - first) % 4)
		return 2;
	for (int i = first; i + 3 < argc; i += 4) {
		uint32_t a = (uint32_t)strtoul(argv[i + 1], NULL, 16);
		unsigned int k;

		for (k = 0; k < sizeof(ops) / sizeof(ops[0]) && strcmp(argv[i], ops[k].name); k++)
			;
		if (k == sizeof(ops) / sizeof(ops[0]))
			return 2;
		/* the op word as a program holds it: the code, with flags and an argument above it */
		uint32_t b = (uint32_t)strtoul(argv[i + 2], NULL, 16), c = (uint32_t)strtoul(argv[i + 3], NULL, 16);

		puts(ctl_denied(ops[k].code | 0x12345u << 12, a, b, c) || die_off_denied(ops[k].code, a, b, c, state)
		     ? "denied" : "run");
	}
	return 0;
}
