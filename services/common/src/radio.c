// SPDX-License-Identifier: MIT
/* Our WM's mailbox from the unit itself (radio.h): what host/w1700k/wm.py and rf.py do over ssh,
 * here against the driver's CTL call, so that the unit brings its own radio up with no host.
 * The order of a bring-up is the host controller's (controller.py _load), which is the one
 * that has run on units: the EEPROM into the WM, BRINGUP, then per band FILTER, SETUP and
 * CAPTURE, the captured band last, SELECT, the gain, and the synthesizers' locks.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "hw/mt7996/probe_page.h"
#include "radio.h"
#include "radio/radio_cmd.h"
#include "wm/wm.h"

#define IOCTL_WORDS 64u			/* W1700K_SDR_CTL_MAX */
#define STATE_WORDS 12u			/* REQ .. CHUNK1 */
#define POLL_MS 2

static int fail(struct radio_err *err, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	if (err)
		vsnprintf(err->text, sizeof(err->text), fmt, ap);
	va_end(ap);
	return -1;
}

static int rd(const struct radio_io *io, uint32_t addr, uint32_t *out, unsigned int n, struct radio_err *err)
{
	for (unsigned int at = 0; at < n; at += IOCTL_WORDS) {
		unsigned int k = n - at < IOCTL_WORDS ? n - at : IOCTL_WORDS;
		int rc = io->ctl(io->ctx, NULL, NULL, 0, addr + 4 * at, out + at, (int)k);

		if (rc)
			return fail(err, "mailbox read at %#x failed (%d)", addr + 4 * at, rc);
	}
	return 0;
}

static int wr(const struct radio_io *io, const uint32_t *addr, const uint32_t *val, unsigned int n,
	      struct radio_err *err)
{
	for (unsigned int at = 0; at < n; at += IOCTL_WORDS) {
		unsigned int k = n - at < IOCTL_WORDS ? n - at : IOCTL_WORDS;
		int rc = io->ctl(io->ctx, addr + at, val + at, (int)k, 0, NULL, 0);

		if (rc)
			return fail(err, "mailbox write at %#x failed (%d)", addr[at], rc);
	}
	return 0;
}

int radio_status(const struct radio_io *io, uint32_t *words, struct radio_err *err)
{
	return rd(io, WM_STATUS, words, WM_STATUS_WORDS, err);
}

int radio_wait_running(const struct radio_io *io, int timeout_ms, struct radio_err *err)
{
	uint32_t st[WM_STATUS_WORDS], first = 0;
	int seen = 0;

	for (int waited = 0;; waited += 50) {
		if (radio_status(io, st, err))
			return -1;
		if (st[WM_MAGIC_AT / 4] == WM_MAGIC && st[WM_STATE_AT / 4] == WM_STATE_TRAPPED)
			return fail(err, "our WM trapped: cause %#x at %#x", st[WM_TRAP_CAUSE / 4], st[WM_TRAP_EPC / 4]);
		if (st[WM_MAGIC_AT / 4] == WM_MAGIC && st[WM_STATE_AT / 4] == WM_STATE_RUNNING) {
			if (seen && st[WM_BEATS_AT / 4] != first)
				break;
			first = st[WM_BEATS_AT / 4];
			seen = 1;
		}
		if (waited >= timeout_ms)
			return fail(err, st[WM_MAGIC_AT / 4] == WM_MAGIC ? "our WM does not run its loop" : "our WM did not start");
		io->nap(io->ctx, 50);
	}
	if (st[WM_VERSION_AT / 4] != WM_VERSION)
		return fail(err, "the WM is version %u and this program was built for %u: one build for both",
			    st[WM_VERSION_AT / 4], (unsigned int)WM_VERSION);
	return 0;
}

/* ---- programs for the control interpreter (firmware/stream/ctl.h) ---------------------------- */

static int post(const struct radio_io *io, const uint32_t (*ops)[4], unsigned int n, uint32_t *req,
		struct radio_err *err)
{
	uint32_t st[STATE_WORDS], addr[4 * MT7996_PROBE_CTL_MAX], val[4 * MT7996_PROBE_CTL_MAX], tail_a[3], tail_v[3];

	if (!n || n > MT7996_PROBE_CTL_MAX)
		return fail(err, "a program is 1 to %u ops", MT7996_PROBE_CTL_MAX);
	if (rd(io, MT7996_PROBE_CTL_REQ, st, STATE_WORDS, err))
		return -1;
	if (st[0] != st[1])
		return fail(err, "a program is still running (request %u, acknowledged %u)", st[0], st[1]);
	for (unsigned int k = 0; k < n; k++)
		for (unsigned int i = 0; i < 4; i++) {
			addr[4 * k + i] = MT7996_PROBE_CTL_OP(k) + 4 * i;
			val[4 * k + i] = ops[k][i];
		}
	if (wr(io, addr, val, 4 * n, err))
		return -1;
	*req = st[0] + 1 ? st[0] + 1 : 1;
	tail_a[0] = MT7996_PROBE_CTL_COUNT;
	tail_v[0] = n;
	tail_a[1] = MT7996_PROBE_CTL_CLEANUP;
	tail_v[1] = 0;
	tail_a[2] = MT7996_PROBE_CTL_REQ;
	tail_v[2] = *req;
	return wr(io, tail_a, tail_v, 3, err);
}

/* Until the program is acknowledged: its status, and its first `n` results. */
static int finish(const struct radio_io *io, uint32_t req, uint32_t *res, unsigned int n, int timeout_ms,
		  uint32_t *status, struct radio_err *err)
{
	uint32_t st[STATE_WORDS];

	for (int waited = 0;; waited += POLL_MS) {
		if (rd(io, MT7996_PROBE_CTL_REQ, st, STATE_WORDS, err))
			return -1;
		if (st[1] == req)
			break;
		if (waited >= timeout_ms) {
			uint32_t wm[WM_STATUS_WORDS];

			if (!radio_status(io, wm, NULL) && wm[WM_STATE_AT / 4] != WM_STATE_RUNNING)
				return fail(err, "our WM trapped: cause %#x at %#x", wm[WM_TRAP_CAUSE / 4],
					    wm[WM_TRAP_EPC / 4]);
			return fail(err, "program %u not acknowledged in %d ms", req, timeout_ms);
		}
		io->nap(io->ctx, POLL_MS);
	}
	*status = st[2];
	return n ? rd(io, MT7996_PROBE_CTL_RES(0), res, n, err) : 0;
}

static int run(const struct radio_io *io, const uint32_t (*ops)[4], unsigned int n, uint32_t *res,
	       struct radio_err *err)
{
	uint32_t req = 0, status = 0;

	if (post(io, ops, n, &req, err) || finish(io, req, res, res ? n : 0, 2000, &status, err))
		return -1;
	if (status)
		return fail(err, "op %u of a program failed with status %u", status >> 8, status & 0xffu);
	return 0;
}

int radio_put_eeprom(const struct radio_io *io, const uint8_t *image, struct radio_err *err)
{
	uint32_t st[WM_STATUS_WORDS], ops[MT7996_PROBE_CTL_MAX][4], back[MT7996_PROBE_CTL_MAX], base;
	const unsigned int words = RADIO_EEPROM_BYTES / 4;

	if (radio_status(io, st, err))
		return -1;
	base = st[WM_RADIO_EE / 4];
	for (int pass = 0; pass < 2; pass++)
		for (unsigned int at = 0; at < words; at += MT7996_PROBE_CTL_MAX) {
			unsigned int n = words - at < MT7996_PROBE_CTL_MAX ? words - at : MT7996_PROBE_CTL_MAX;

			for (unsigned int k = 0; k < n; k++) {
				const uint8_t *b = image + 4 * (at + k);

				ops[k][0] = pass ? MT7996_PROBE_CTL_OP_R32 : MT7996_PROBE_CTL_OP_W32;
				ops[k][1] = base + 4 * (at + k);
				ops[k][2] = pass ? 0 : (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
				ops[k][3] = 0;
			}
			if (run(io, (const uint32_t (*)[4])ops, n, pass ? back : NULL, err))
				return -1;
			for (unsigned int k = 0; pass && k < n; k++) {
				const uint8_t *b = image + 4 * (at + k);

				if (back[k] != ((uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24))
					return fail(err, "the EEPROM image did not land in our WM (word %u)", at + k);
			}
		}
	if (radio_status(io, st, err))
		return -1;
	if (st[WM_STATE_AT / 4] != WM_STATE_RUNNING)
		return fail(err, "our WM stopped while it took the EEPROM image");
	return 0;
}

int radio_rf(const struct radio_io *io, uint32_t command, uint32_t band, uint32_t b, uint32_t c,
	     uint32_t *outs, struct radio_err *err)
{
	const uint32_t op[1][4] = { { MT7996_PROBE_CTL_OP_RF, command | band << 8, b, c } };
	uint32_t req = 0, status = 0, res = 0, block[4 + MT7996_PROBE_CTL_RF_OUT_MAX];

	if (post(io, op, 1, &req, err) || finish(io, req, &res, 1, 2000, &status, err))
		return -1;
	if (status)
		return fail(err, "RF command %u on band %u: status %u at op %u of its program", command, band,
			    status & 0xffu, res >> 8);
	if (rd(io, MT7996_PROBE_CTL_RF_BASE, block, 4 + MT7996_PROBE_CTL_RF_OUT_MAX, err))
		return -1;
	if (outs)
		memcpy(outs, block + 4, MT7996_PROBE_CTL_RF_OUT_MAX * sizeof(*outs));
	return (int)res;
}

/* ---- radio commands (firmware/radio/radio_cmd.h) ---------------------------------------------- */

int radio_post(const struct radio_io *io, uint32_t op, const uint32_t *args, uint32_t *req, struct radio_err *err)
{
	uint32_t st[WM_STATUS_WORDS], addr[6], val[6];

	if (radio_status(io, st, err))
		return -1;
	if (st[WM_RADIO_REQ / 4] != st[WM_RADIO_ACK / 4])
		return fail(err, "a radio command is still running");
	*req = st[WM_RADIO_REQ / 4] + 1 ? st[WM_RADIO_REQ / 4] + 1 : 1;
	addr[0] = WM_STATUS + WM_RADIO_OP;
	val[0] = op;
	for (unsigned int i = 0; i < 4; i++) {
		addr[1 + i] = WM_STATUS + WM_RADIO_ARG(i);
		val[1 + i] = args ? args[i] : 0;
	}
	addr[5] = WM_STATUS + WM_RADIO_REQ;
	val[5] = *req;
	return wr(io, addr, val, 6, err);
}

int radio_acked(const struct radio_io *io, uint32_t req, uint32_t *res, struct radio_err *err)
{
	uint32_t st[WM_STATUS_WORDS];

	if (radio_status(io, st, err))
		return -1;
	if (st[WM_STATE_AT / 4] != WM_STATE_RUNNING)
		return fail(err, "our WM trapped: cause %#x at %#x", st[WM_TRAP_CAUSE / 4], st[WM_TRAP_EPC / 4]);
	if (st[WM_RADIO_ACK / 4] != req)
		return 0;
	*res = st[WM_RADIO_RES / 4];
	if (*res && err)
		snprintf(err->text, sizeof(err->text), "result %u (failure %u at %#x)", *res,
			 st[WM_RADIO_FAIL_CODE / 4], st[WM_RADIO_FAIL_ARG / 4]);
	return 1;
}

int radio_cmd(const struct radio_io *io, const char *name, uint32_t op, uint32_t a0, uint32_t a1, uint32_t a2,
	      uint32_t a3, int timeout_ms, struct radio_err *err)
{
	const uint32_t args[4] = { a0, a1, a2, a3 };
	struct radio_err why = { "" };
	uint32_t req, res = 0;
	int got;

	if (radio_post(io, op, args, &req, err))
		return -1;
	for (int waited = 0;; waited += 20) {
		got = radio_acked(io, req, &res, &why);
		if (got < 0)
			return fail(err, "%s: %s", name, why.text);
		if (got)
			break;
		if (waited >= timeout_ms)
			return fail(err, "%s did not finish in %d ms", name, timeout_ms);
		io->nap(io->ctx, 20);
	}
	return res ? fail(err, "%s: %s", name, why.text) : 0;
}

int radio_bring_up(const struct radio_io *io, const struct radio_plan *plan, const uint8_t *eeprom,
		   struct radio_err *err)
{
	/* The other bands as the host controller leaves them, then ours. */
	static const struct { uint32_t band; uint64_t lo; uint32_t bw, filter; } rest[2] = {
		{ 1, 5250000000ull, 3, 320 }, { 2, 6105000000ull, 3, 320 },
	};
	uint32_t outs[MT7996_PROBE_CTL_RF_OUT_MAX];
	int rc;

	if (radio_wait_running(io, 5000, err) || radio_put_eeprom(io, eeprom, err) ||
	    radio_cmd(io, "bringup", RADIO_OP_BRINGUP, 0, 0, 0, 0, 60000, err))
		return -1;
	for (int i = 0; i < 3; i++) {
		uint32_t band = i < 2 ? rest[i].band : 0, bw = i < 2 ? rest[i].bw : plan->bw;
		uint32_t filter = i < 2 ? rest[i].filter : plan->filter_mhz;
		uint64_t lo = i < 2 ? rest[i].lo : plan->lo_hz;

		if (radio_rf(io, MT7996_PROBE_CTL_RF_FILTER, band, filter, 0, NULL, err) < 0 ||
		    radio_cmd(io, "setup", RADIO_OP_SETUP, band, (uint32_t)lo, (uint32_t)(lo >> 32), bw, 60000, err) ||
		    radio_cmd(io, "capture", RADIO_OP_CAPTURE, band, bw, 0, 0, 60000, err))
			return -1;
	}
	if (radio_cmd(io, "select", RADIO_OP_SELECT, 0, 0, 0, 0, 60000, err) || radio_gain(io, plan->lna, plan->lpf, err))
		return -1;
	rc = radio_rf(io, MT7996_PROBE_CTL_RF_LOCKS, 0, 0, 0, outs, err);
	if (rc < 0)
		return -1;
	if (outs[0] & 3u)
		return fail(err, "band 0's synthesizer is not in lock at %.3f MHz; if it stays so, the unit needs "
			    "a power cycle", (double)plan->lo_hz / 1e6);
	return 0;
}

int radio_gain(const struct radio_io *io, int lna, int lpf, struct radio_err *err)
{
	int rc = lna < 0 ? radio_rf(io, MT7996_PROBE_CTL_RF_GAIN, 0, MT7996_PROBE_CTL_RF_GAIN_AGC, 0, NULL, err)
			 : radio_rf(io, MT7996_PROBE_CTL_RF_GAIN, 0, (uint32_t)lna, (uint32_t)lpf, NULL, err);

	return rc < 0 ? -1 : 0;
}
