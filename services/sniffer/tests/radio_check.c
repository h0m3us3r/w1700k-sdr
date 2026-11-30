// SPDX-License-Identifier: MIT
/* radio_check [trap | fail OP | unlocked | busy]
 *
 * radio.c against a model of our WM's mailbox page: what a bring-up writes to it, in order, as
 * lines on stdout. For tests/test_sniffer_radio.py. The model (wm_model.h) answers a radio
 * command and a control program at the call after the one that posted it, as a WM between two
 * polls does.
 */
#include "wm_model.h"

static int ctl(void *ctx, const uint32_t *addr, const uint32_t *val, int n, uint32_t read_addr, uint32_t *read,
	       int n_read)
{
	(void)ctx;
	calls++;
	if (n > 64 || n_read > 64)
		return -22;
	wm_step();
	for (int i = 0; i < n; i++)
		*at(addr[i]) = val[i];
	for (int i = 0; i < n_read; i++)
		read[i] = *at(read_addr + 4u * (uint32_t)i);
	return 0;
}

static void nap(void *ctx, int ms)
{
	(void)ctx;
	(void)ms;
}

int main(int argc, char **argv)
{
	const struct radio_io io = { .ctl = ctl, .nap = nap };
	const struct radio_plan plan = { .lo_hz = 2442000000ull, .bw = 2, .filter_mhz = 160, .lna = 3, .lpf = 9 };
	struct radio_err err = { "" };
	uint8_t image[RADIO_EEPROM_BYTES];
	uint32_t *st = at(WM_STATUS);
	int rc;

	if (argc > 1)
		mode = argv[1];
	if (!strcmp(mode, "fail") && argc > 2)
		fail_op = atoi(argv[2]);
	for (size_t i = 0; i < sizeof(image); i++)
		image[i] = (uint8_t)(i * 7 + 3);
	wm_out = stdout;
	wm_boot();
	if (!strcmp(mode, "version"))
		st[WM_VERSION_AT / 4] = WM_VERSION + 1;
	if (!strcmp(mode, "busy")) {	/* a stream another has started: acknowledged only when it ends */
		st[WM_RADIO_REQ / 4] = seen = 5;
		st[WM_RADIO_OP / 4] = RADIO_OP_STREAM;
	}
	rc = !strcmp(mode, "busy") ? radio_cmd(&io, "select", RADIO_OP_SELECT, 0, 0, 0, 0, 100, &err)
				   : radio_bring_up(&io, &plan, image, &err);
	printf("result %d %s\n", rc, err.text);
	printf("eeprom %s\n", memcmp(ee, image, sizeof(image)) ? "differs" : "landed");
	return 0;
}
