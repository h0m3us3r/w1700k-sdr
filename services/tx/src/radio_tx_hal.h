/* SPDX-License-Identifier: MIT
 * Low-level MT7996 TX/RX full-duplex HAL for w1700k-tx.
 * Uses only the documented /dev/w1700k-sdr ABI; ePA/FEM strictly OFF.
 */
#ifndef RADIO_TX_HAL_H
#define RADIO_TX_HAL_H

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "w1700k_sdr.h"
#include "radio.h"
#include "hw/mt7996/probe_page.h"
#include "hw/mt7996/dsp.h"
#include "wm/wm.h"
#include "radio/radio_cmd.h"
#include "dsp_layout.h"
#include "dsp_tx_blob.h"
#include "wm_helper_blob.h"

#define SLICE_BYTES         8192u
#define WM_HELPER_CODE_ADDR 0x0090d000u
#define WM_HELPER_DATA_ADDR 0x0090d500u
#define WM_HELPER_MAX_WORDS 1728u /* 6912 B staging in 0x0090d500..0x0090efff */
#define RING_WORDS          8192u /* 32 KiB DTCM ring buffer */
#define RING_MASK           (RING_WORDS - 1u)

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }
static void on_usr1(int s) { (void)s; }

struct dev {
	int fd;
	uint32_t caps;
	void *map;
	size_t map_len;
	const struct w1700k_sdr_stream_ring *ring;
	const uint8_t *slices;
	uint32_t n_slices;
	pthread_t pump;
	struct w1700k_sdr_stream_rx rx;
	atomic_int done;
	int rc, err;
};

static inline int dev_has_stream_tx(struct dev *d)
{
	if (!d || d->fd < 0) return 0;
	if (!d->caps) {
		struct w1700k_sdr_info info;
		memset(&info, 0, sizeof(info));
		if (ioctl(d->fd, W1700K_SDR_GET_INFO, &info) == 0)
			d->caps = info.capabilities;
	}
	return (d->caps & W1700K_SDR_CAP_STREAM_TX) != 0;
}

static inline int dev_stream_tx_send(struct dev *d, const void *buf, size_t bytes, uint32_t timeout_ms)
{
	struct w1700k_sdr_stream_tx req;
	memset(&req, 0, sizeof(req));
	req.data = (uint64_t)(uintptr_t)buf;
	req.bytes = (uint32_t)bytes;
	req.chunk_bytes = W1700K_SDR_STREAM_TX_CHUNK_MAX;
	req.timeout_ms = timeout_ms ? timeout_ms : 2000u;
	if (ioctl(d->fd, W1700K_SDR_STREAM_TX, &req) < 0)
		return -errno;
	return req.result;
}

static inline double now_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int dev_ctl(void *ctx, const uint32_t *a, const uint32_t *v, int n,
		   uint32_t ra, uint32_t *rv, int rn)
{
	struct dev *d = ctx;
	struct w1700k_sdr_ctl c = {
		.count = (uint32_t)n, .read_count = (uint32_t)rn,
		.read_address = ra, .timeout_ms = 5000,
	};
	for (int i = 0; i < n; i++) { c.address[i] = a[i]; c.value[i] = v[i]; }
	if (ioctl(d->fd, W1700K_SDR_CTL, &c) < 0) return -errno;
	if (c.result) return c.result;
	for (int i = 0; i < rn; i++) rv[i] = c.read[i];
	return 0;
}

static void dev_nap(void *ctx, int ms) { (void)ctx; usleep((useconds_t)ms * 1000u); }

static int sram_write(const struct radio_io *io, uint32_t addr, const uint32_t *words, unsigned n)
{
	unsigned off = 0;
	while (off < n) {
		unsigned chunk = n - off;
		if (chunk > W1700K_SDR_CTL_MAX) chunk = W1700K_SDR_CTL_MAX;
		uint32_t a[W1700K_SDR_CTL_MAX];
		for (unsigned i = 0; i < chunk; i++) a[i] = addr + 4u * (off + i);
		int rc = io->ctl(io->ctx, a, words + off, (int)chunk, 0, NULL, 0);
		if (rc) return rc;
		off += chunk;
	}
	return 0;
}

static int wm_unlock_guarded(const struct radio_io *io, int allow_antenna)
{
	uint32_t a = WM_STATUS + WM_UNLOCK;
	uint32_t v = allow_antenna ? WM_UNLOCK_MAGIC : MT7996_PROBE_OWN_WM_LOOPBACK_MAGIC;
	return io->ctl(io->ctx, &a, &v, 1, 0, NULL, 0);
}

static int wm_unlock(const struct radio_io *io)
{
	return wm_unlock_guarded(io, 1);
}

static int wm_call(const struct radio_io *io, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t *ret)
{
	uint32_t before = 0;
	int rc = io->ctl(io->ctx, NULL, NULL, 0, WM_STATUS + WM_CALLS, &before, 1);
	if (rc) return rc;
	uint32_t a[5] = {
		WM_STATUS + WM_ARG(0), WM_STATUS + WM_ARG(1),
		WM_STATUS + WM_ARG(2), WM_STATUS + WM_ARG(3),
		WM_STATUS + WM_CALL,
	};
	uint32_t v[5] = { a0, a1, a2, 0, fn };
	rc = io->ctl(io->ctx, a, v, 5, 0, NULL, 0);
	if (rc) return rc;
	for (int w = 0; w < 50000; w++) {
		uint32_t st[24] = { 0 };
		rc = io->ctl(io->ctx, NULL, NULL, 0, WM_STATUS, st, 24);
		if (rc) return rc;
		if (st[WM_CALLS / 4] != before) {
			if (ret) *ret = st[WM_RET / 4];
			return 0;
		}
		if (w > 20) usleep(50);
	}
	fprintf(stderr, "wm_call timeout (fn=%#x)\n", fn);
	return -ETIMEDOUT;
}

static int run_ops(const struct radio_io *io, const uint32_t ops[][4], unsigned n, uint32_t *outs)
{
	uint32_t req_now = 0;
	if (io->ctl(io->ctx, NULL, NULL, 0, MT7996_PROBE_CTL_REQ, &req_now, 1)) return -1;
	uint32_t next_req = req_now + 1u;
	uint32_t a[W1700K_SDR_CTL_MAX], v[W1700K_SDR_CTL_MAX];
	unsigned w = 0;
	a[w] = MT7996_PROBE_CTL_COUNT; v[w] = n; w++;
	for (unsigned i = 0; i < n; i++) {
		uint32_t base = MT7996_PROBE_CTL_OP(i);
		a[w] = base + 0u;  v[w] = ops[i][0]; w++;
		a[w] = base + 4u;  v[w] = ops[i][1]; w++;
		a[w] = base + 8u;  v[w] = ops[i][2]; w++;
		a[w] = base + 12u; v[w] = ops[i][3]; w++;
	}
	a[w] = MT7996_PROBE_CTL_CLEANUP; v[w] = 0; w++;
	a[w] = MT7996_PROBE_CTL_REQ;     v[w] = next_req; w++;
	if (io->ctl(io->ctx, a, v, (int)w, 0, NULL, 0)) return -1;
	uint32_t hdr[2] = { 0, 0 };
	for (int t = 0; t < 5000; t++) {
		if (io->ctl(io->ctx, NULL, NULL, 0, MT7996_PROBE_CTL_ACK, hdr, 2)) return -1;
		if (hdr[0] == next_req) break;
		usleep(200);
	}
	if (hdr[0] != next_req || hdr[1] != 0) {
		fprintf(stderr, "run_ops err: req=%u ack=%u status=%u\n", next_req, hdr[0], hdr[1]);
		return -1;
	}
	if (outs && io->ctl(io->ctx, NULL, NULL, 0, MT7996_PROBE_CTL_RES(0), outs, (int)n))
		return -1;
	return 0;
}

static int r32(const struct radio_io *io, uint32_t addr, uint32_t *val)
{
	uint32_t op[1][4] = { { MT7996_PROBE_CTL_OP_R32, addr, 0, 0 } };
	return run_ops(io, op, 1, val);
}
static int w32(const struct radio_io *io, uint32_t addr, uint32_t val)
{
	uint32_t op[1][4] = { { MT7996_PROBE_CTL_OP_W32, addr, val, 0 } };
	return run_ops(io, op, 1, NULL);
}
static int rmw32(const struct radio_io *io, uint32_t addr, uint32_t mask, uint32_t val)
{
	uint32_t op[1][4] = { { MT7996_PROBE_CTL_OP_RMW32, addr, mask, val } };
	return run_ops(io, op, 1, NULL);
}
static int aw(const struct radio_io *io, uint32_t die, uint32_t k, uint32_t idx, uint32_t val)
{
	uint32_t op[1][4] = { { MT7996_PROBE_CTL_OP_AW, (die << 16) | (k << 12) | (idx & 0xfffu), val, 0 } };
	return run_ops(io, op, 1, NULL);
}
static int armw(const struct radio_io *io, uint32_t die, uint32_t k, uint32_t idx, uint32_t mask, uint32_t val)
{
	uint32_t op[1][4] = { { MT7996_PROBE_CTL_OP_ARMW, (die << 16) | (k << 12) | (idx & 0xfffu), mask, val } };
	return run_ops(io, op, 1, NULL);
}

static int stage_wm_helper(const struct radio_io *io)
{
	unsigned nw = (unsigned)(sizeof(wm_helper_blob) / sizeof(wm_helper_blob[0]));
	return sram_write(io, WM_HELPER_CODE_ADDR, wm_helper_blob, nw);
}

static int fast_write_words(const struct radio_io *io, uint32_t dst, const uint32_t *words, unsigned n)
{
	unsigned off = 0;
	while (off < n) {
		unsigned chunk = n - off;
		if (chunk > WM_HELPER_MAX_WORDS) chunk = WM_HELPER_MAX_WORDS;
		if (sram_write(io, WM_HELPER_DATA_ADDR, words + off, chunk)) return -1;
		uint32_t ret = 0;
		if (wm_call(io, WM_HELPER_CODE_ADDR, 0u, dst + 4u * off, chunk, &ret)) return -1;
		off += chunk;
	}
	return 0;
}

static int fast_ring_push(const struct radio_io *io, uint32_t dtcm, const uint32_t *words, unsigned n, uint32_t *new_head)
{
	if (n > WM_HELPER_MAX_WORDS) return -EINVAL;
	if (sram_write(io, WM_HELPER_DATA_ADDR, words, n)) return -1;
	return wm_call(io, WM_HELPER_CODE_ADDR, 1u, dtcm, n, new_head);
}

static int dsp_boot_tx(const struct radio_io *io, uint32_t b)
{
	uint32_t bit = 1u << b;
	uint32_t itcm = MT7996_DSP_MCU_ITCM(b);
	uint32_t dtcm = MT7996_DSP_MCU_DTCM(b);
	uint32_t ctrl = MT7996_DSP_MCU_CTRL(b);
	uint32_t magic = 0;

	if (!r32(io, dtcm, &magic) && magic == DSP_TX_MAGIC) {
		w32(io, dtcm + 0x08u, DSP_CMD_IDLE);
		return 0;
	}
	/* Hold core cleanly halted in RESET with TCM clock ON so ITCM is safely writable */
	if (rmw32(io, MT7996_DSP_CORE_ENABLE, bit, 0) ||
	    rmw32(io, MT7996_DSP_CORE_RESET, bit, bit)) return -1;
	usleep(1000);
	if (rmw32(io, MT7996_DSP_CORE_ENABLE, bit, bit)) return -1;
	usleep(1000);
	w32(io, ctrl + MT7996_DSP_CTRL_READY, 0);
	w32(io, ctrl + MT7996_DSP_CTRL_TAG, 0);
	w32(io, dtcm, 0);

	unsigned nw = (unsigned)(sizeof(dsp_tx_blob) / sizeof(dsp_tx_blob[0]));
	if (fast_write_words(io, itcm, dsp_tx_blob, nw)) return -1;

	/* Release RESET (pulse ENABLE once more to guarantee clean reset vector fetch) */
	if (rmw32(io, MT7996_DSP_CORE_ENABLE, bit, 0)) return -1;
	usleep(1000);
	if (rmw32(io, MT7996_DSP_CORE_ENABLE, bit, bit) ||
	    rmw32(io, MT7996_DSP_CORE_RESET, bit, 0)) return -1;

	for (int t = 0; t < 100; t++) {
		usleep(2000);
		if (!r32(io, dtcm, &magic) && magic == DSP_TX_MAGIC) return 0;
	}
	fprintf(stderr, "DSP%u did not reach TXIR v2 magic (got %#x)\n", b, magic);
	return -1;
}

static int tx_dfe_arm(const struct radio_io *io, uint32_t b, uint32_t ant_mask, uint32_t idle_word, int dig_gain_q3)
{
	uint32_t B = b << 20;
	if (dig_gain_q3 < -128) dig_gain_q3 = -128;
	if (dig_gain_q3 > 127) dig_gain_q3 = 127;
	uint32_t fd34 = 0x80008000u | (((uint32_t)dig_gain_q3 & 0xffu) << 16);

	rmw32(io, 0x830a3000u + B, 0x8u, 0x8u);
	w32(io, 0x83007254u + B, (ant_mask & 1u) ? 0xf0u : 0xe0u);
	w32(io, 0x83017254u + B, (ant_mask & 2u) ? 0xf0u : 0xe0u);
	w32(io, 0x83027254u + B, (ant_mask & 4u) ? 0xf0u : 0xe0u);
	w32(io, 0x83037254u + B, (ant_mask & 8u) ? 0xf0u : 0xe0u);
	rmw32(io, 0x83080070u + B, 0xff00ff00u, 0xff00ff00u);
	rmw32(io, 0x83081044u + B, 0x3u, 0x3u);

	uint32_t ops[15][4] = {
		{ MT7996_PROBE_CTL_OP_RMW32, 0x8308fd00u + B, 0xe0000000u, 0 },
		{ MT7996_PROBE_CTL_OP_W32,   0x830ad4d0u + B, ((ant_mask & 0xfu) << 24) | 0x101f1f01u, 0 },
		{ MT7996_PROBE_CTL_OP_W32,   0x830ad4d8u + B, 0x101f1f00u, 0 },
		{ MT7996_PROBE_CTL_OP_W32,   0x8308fd34u + B, fd34, 0 },
		{ MT7996_PROBE_CTL_OP_W32,   0x8308fc00u + B, 0xc2030000u, 0 },
		{ MT7996_PROBE_CTL_OP_W32,   0x8308fc08u + B, idle_word, 0 },
		{ MT7996_PROBE_CTL_OP_W32,   0x8308fc0cu + B, 0x00010122u, 0 },
		{ MT7996_PROBE_CTL_OP_RMW32, 0x8300d008u + B, 0xc0u, (ant_mask & 1u) ? 0xc0u : 0x40u },
		{ MT7996_PROBE_CTL_OP_RMW32, 0x8301d008u + B, 0xc0u, (ant_mask & 2u) ? 0xc0u : 0x40u },
		{ MT7996_PROBE_CTL_OP_RMW32, 0x8302d008u + B, 0xc0u, (ant_mask & 4u) ? 0xc0u : 0x40u },
		{ MT7996_PROBE_CTL_OP_RMW32, 0x8303d008u + B, 0xc0u, (ant_mask & 8u) ? 0xc0u : 0x40u },
		{ MT7996_PROBE_CTL_OP_RMW32, 0x83080004u + B, 0x01b60000u, 0x01b60000u },
		{ MT7996_PROBE_CTL_OP_W32,   0x83080008u + B, 0xffffffffu, 0 },
		{ MT7996_PROBE_CTL_OP_W32,   0x8308fc20u + B, 0x00000001u, 0 },
		{ MT7996_PROBE_CTL_OP_W32,   0x8308fc0cu + B, 0x00010123u, 0 },
	};
	if (run_ops(io, ops, 15, NULL)) return -1;
	uint32_t ops2[2][4] = {
		{ MT7996_PROBE_CTL_OP_W32, 0x8308fc0cu + B, 0x00010122u, 0 },
		{ MT7996_PROBE_CTL_OP_W32, 0x8308fc00u + B, 0xc2030000u, 0 },
	};
	return run_ops(io, ops2, 2, NULL);
}

static void tx_dfe_disarm(const struct radio_io *io, uint32_t b)
{
	uint32_t B = b << 20;
	uint32_t ops[15][4] = {
		{ MT7996_PROBE_CTL_OP_RMW32, 0x83080004u + B, 0x01b60000u, 0 },
		{ MT7996_PROBE_CTL_OP_RMW32, 0x83080008u + B, 0xfdffffffu, 0 },
		{ MT7996_PROBE_CTL_OP_W32,   0x8308fc20u + B, 0, 0 },
		{ MT7996_PROBE_CTL_OP_RMW32, 0x8308fd00u + B, 0x80000000u, 0x80000000u },
		{ MT7996_PROBE_CTL_OP_W32,   0x830ad4d0u + B, 0x01010101u, 0 },
		{ MT7996_PROBE_CTL_OP_W32,   0x830ad4d8u + B, 0x01010101u, 0 },
		{ MT7996_PROBE_CTL_OP_W32,   0x8308fd34u + B, 0, 0 },
		{ MT7996_PROBE_CTL_OP_W32,   0x8308fc00u + B, 0, 0 },
		{ MT7996_PROBE_CTL_OP_W32,   0x8308fc08u + B, 0, 0 },
		{ MT7996_PROBE_CTL_OP_W32,   0x8308fc0cu + B, 0, 0 },
		{ MT7996_PROBE_CTL_OP_RMW32, 0x8300d008u + B, 0xc0u, 0 },
		{ MT7996_PROBE_CTL_OP_RMW32, 0x8301d008u + B, 0xc0u, 0 },
		{ MT7996_PROBE_CTL_OP_RMW32, 0x8302d008u + B, 0xc0u, 0 },
		{ MT7996_PROBE_CTL_OP_RMW32, 0x8303d008u + B, 0xc0u, 0 },
		{ MT7996_PROBE_CTL_OP_W32,   0x83080070u + B, 0, 0 },
	};
	run_ops(io, ops, 15, NULL);
	w32(io, 0x83081044u + B, 0);
	for (uint32_t wf = 0; wf < 4; wf++)
		w32(io, 0x83007254u + (wf << 16) + B, 0);
}

static void adie_loopback_enable(const struct radio_io *io, uint32_t b)
{
	if (b == 0) {
		for (uint32_t k = 0; k < 4; k++) {
			armw(io, 0, k, 0x001, 0x00030300u, 0x00020300u);
			armw(io, 0, k, 0x605, 0x1u, 0x1u);
		}
		armw(io, 0, 0, 0x060, 0x78u, 0x10u);
		aw(io, 0, 15, 0x070, 0x8888d005u);
		aw(io, 0, 0, 0x600, 0x00010418u);
		aw(io, 0, 0, 0x200, 0x00010010u);
		aw(io, 0, 0, 0x010, 0x40fbfbcfu);
		aw(io, 0, 1, 0x010, 0x000023c1u);
		aw(io, 0, 2, 0x010, 0x000023c1u);
		aw(io, 0, 3, 0x010, 0x000023c1u);
		for (uint32_t k = 0; k < 4; k++) aw(io, 0, k, 0x011, 0x80000000u);
	} else {
		for (uint32_t k = 0; k < 4; k++) {
			armw(io, b, k, 0x001, 0x00030300u, 0x00020300u);
			armw(io, b, k, 0x4a0, 0x00000600u, 0x00000400u);
			armw(io, b, k, 0x477, 0x80000000u, 0x00000000u);
		}
		armw(io, b, 0, 0x13b, 0x80000000u, 0x80000000u);
		armw(io, b, 0, 0x12b, 0x00000001u, 0x00000001u);
		armw(io, b, 15, 0x043, 0xf0000000u, 0xb0000000u);
		aw(io, b, 0, 0x600, 0x00010110u);
		armw(io, b, 0, 0x240, 0x40000000u, 0x40000000u);
		armw(io, b, 0, 0x241, 0x0fe00000u, 0x02800000u);
		aw(io, b, 0, 0x010, 0x40fbfbc5u);
		aw(io, b, 1, 0x010, 0x000023c1u);
		aw(io, b, 2, 0x010, 0x000023c1u);
		aw(io, b, 3, 0x010, 0x000023c1u);
		for (uint32_t k = 0; k < 4; k++) aw(io, b, k, 0x011, 0x80000000u);
		aw(io, b, 0, 0x010, 0x40fbfbcfu);
	}
}

static void adie_loopback_disable(const struct radio_io *io, uint32_t b)
{
	if (b == 0) {
		for (uint32_t k = 0; k < 4; k++) {
			aw(io, 0, k, 0x011, 0);
			aw(io, 0, k, 0x010, 0);
			aw(io, 0, k, 0x001, 0);
			aw(io, 0, k, 0x605, 0x00010000u);
		}
		aw(io, 0, 0, 0x060, 0);
		aw(io, 0, 0, 0x200, 0);
		aw(io, 0, 0, 0x600, 0x00000806u);
		aw(io, 0, 15, 0x070, 0x00000005u);
	} else {
		for (uint32_t k = 0; k < 4; k++) {
			aw(io, b, k, 0x011, 0);
			aw(io, b, k, 0x010, 0);
			aw(io, b, k, 0x001, 0);
			aw(io, b, k, 0x4a0, 0x00080000u);
			aw(io, b, k, 0x477, 0xd0f01007u);
		}
		aw(io, b, 0, 0x13b, 0x04da6d36u);
		aw(io, b, 0, 0x12b, b == 1 ? 0x2u : 0x0u);
		aw(io, b, 15, 0x043, 0);
		aw(io, b, 0, 0x600, 0x00000806u);
		aw(io, b, 0, 0x240, 0);
		aw(io, b, 0, 0x241, 0);
	}
}

enum tx_rf_mode {
	TX_MODE_LOOPBACK = 0,
	TX_MODE_DIGITAL  = 1,
	TX_MODE_ANTENNA  = 2,
};

static inline const char *tx_mode_name(int mode)
{
	if (mode == TX_MODE_DIGITAL) return "digital";
	if (mode == TX_MODE_ANTENNA) return "antenna";
	return "loopback";
}

static inline int tx_mode_parse(const char *s)
{
	if (!s) return TX_MODE_LOOPBACK;
	if (!strcmp(s, "digital")) return TX_MODE_DIGITAL;
	if (!strcmp(s, "antenna")) return TX_MODE_ANTENNA;
	return TX_MODE_LOOPBACK;
}

static void adie_tx_antenna_enable(const struct radio_io *io, uint32_t b)
{
	if (b == 0) {
		for (uint32_t k = 0; k < 4; k++) {
			armw(io, 0, k, 0x001, 0x00030300u, 0x00020300u);
			armw(io, 0, k, 0x605, 0x1u, 0x1u);
		}
		aw(io, 0, 15, 0x070, 0x8888d005u);
		aw(io, 0, 0, 0x600, 0x00010418u);
		aw(io, 0, 0, 0x200, 0x00010010u);
		aw(io, 0, 0, 0x010, 0x01f823c5u); /* ADIE_CHAIN_EN_TX (WF0) */
		aw(io, 0, 1, 0x010, 0x000023c1u); /* STANDBY */
		aw(io, 0, 2, 0x010, 0x000023c1u);
		aw(io, 0, 3, 0x010, 0x000023c1u);
		for (uint32_t k = 0; k < 4; k++) aw(io, 0, k, 0x011, 0x80000000u);
		/* Enable external FEM/ePA on WF0 (MT7976 TOP 0x744: pin0=3, pins 2/7/9=2) */
		armw(io, 0, 15, 0x744, 0x000cc033u, 0x00088023u);
	} else {
		for (uint32_t k = 0; k < 4; k++) {
			armw(io, b, k, 0x001, 0x00030300u, 0x00020300u);
			armw(io, b, k, 0x4a0, 0x00000600u, 0x00000400u);
			armw(io, b, k, 0x477, 0x80000000u, 0x00000000u);
		}
		aw(io, b, 0, 0x600, 0x00010110u);
		armw(io, b, 0, 0x240, 0x40000000u, 0x40000000u);
		armw(io, b, 0, 0x241, 0x0fe00000u, 0x02800000u);
		aw(io, b, 0, 0x010, 0x01f823c5u); /* ADIE_CHAIN_EN_TX (WF0) */
		aw(io, b, 1, 0x010, 0x000023c1u);
		aw(io, b, 2, 0x010, 0x000023c1u);
		aw(io, b, 3, 0x010, 0x000023c1u);
		for (uint32_t k = 0; k < 4; k++) aw(io, b, k, 0x011, 0x80000000u);
		/* Enable external FEM/ePA on WF0 (MT7977 TOP 0x4a8: [4:0]=1<<0, then [5]=1) */
		aw(io, b, 15, 0x4a8, 0x00000001u);
		aw(io, b, 15, 0x4a8, 0x00000021u);
	}
}

static void adie_tx_antenna_disable(const struct radio_io *io, uint32_t b)
{
	/* Turn off external FEM/ePA first before disarming A-die chains */
	if (b == 0)
		armw(io, 0, 15, 0x744, 0x000cc033u, 0x00000000u);
	else
		aw(io, b, 15, 0x4a8, 0x00000000u);
	adie_loopback_disable(io, b);
}

static inline uint32_t pack_sample(int32_t i, int32_t q, int32_t it, int32_t qt)
{
	int32_t iv = i + it, qv = q - 1024 + qt;
	if (iv < -2048) iv = -2048; else if (iv > 2047) iv = 2047;
	if (qv < -2048) qv = -2048; else if (qv > 2047) qv = 2047;
	return (((uint32_t)iv & 0xfffu) << 16) | ((uint32_t)qv & 0xfffu);
}

static inline int32_t unpack_s14(uint32_t u)
{
	int32_t v = (int32_t)(u & 0x3fffu);
	return (v >= 0x2000) ? (v - 0x4000) : v;
}

static void *pump_main(void *arg)
{
	struct dev *d = arg;
	d->rc = ioctl(d->fd, W1700K_SDR_STREAM_RX, &d->rx);
	d->err = errno;
	atomic_store(&d->done, 1);
	return NULL;
}

/* Capture n_slices of raw 14-bit IQ from rx_band into malloc'd uint32_t array (2048 samples/slice)
 * and optionally save to out_path. Returns sample count or -1.
 */
static int rx_capture_buf(struct dev *d, const struct radio_io *io, uint32_t rx_band,
			  unsigned n_slices, uint32_t **out_words, const char *out_path)
{
	struct radio_err err = { "" };
	if (radio_cmd(io, "select", RADIO_OP_SELECT, rx_band, 0, 0, 0, 10000, &err)) {
		fprintf(stderr, "select rx band %u: %s\n", rx_band, err.text);
		return -1;
	}
	struct w1700k_sdr_stream_rx g = { 0 };
	if (ioctl(d->fd, W1700K_SDR_STREAM_RX, &g) < 0) { perror("STREAM_RX geom"); return -1; }
	d->map_len = (size_t)g.header_bytes + (size_t)g.slices * g.slice_bytes;
	d->map = mmap(NULL, d->map_len, PROT_READ, MAP_SHARED, d->fd, 0);
	if (d->map == MAP_FAILED) { perror("mmap"); d->map = NULL; return -1; }
	d->ring = d->map;
	d->slices = (const uint8_t *)d->map + g.header_bytes;
	d->n_slices = g.slices;

	uint64_t from = __atomic_load_n(&d->ring->completed, __ATOMIC_ACQUIRE);
	const uint32_t args[4] = { RADIO_PACKING_RAW, 0, 0, 0 };
	uint32_t req = 0, res = 0, word = 0;
	if (radio_post(io, RADIO_OP_STREAM, args, &req, &err)) {
		munmap(d->map, d->map_len);
		return -1;
	}
	usleep(20000);
	d->rx = (struct w1700k_sdr_stream_rx){
		.timeout_ms = 5000, .idle_ms = 300,
		.go_address = MT7996_PROBE_WM_GO, .go_value = MT7996_PROBE_GO_MAGIC,
		.stop_address = MT7996_PROBE_WM_GO, .stop_value = MT7996_PROBE_STOP_MAGIC,
	};
	atomic_store(&d->done, 0);
	pthread_create(&d->pump, NULL, pump_main, d);

	int started = 0;
	for (int w = 0; w < 3000; w += 5) {
		usleep(5000);
		if (atomic_load(&d->done)) break;
		if (!io->ctl(io->ctx, NULL, NULL, 0, MT7996_PROBE_WM_GO, &word, 1) && !word) {
			started = 1; break;
		}
	}
	if (started) {
		for (int w = 0; w < 5000 && !g_stop; w += 5) {
			uint64_t cur = __atomic_load_n(&d->ring->completed, __ATOMIC_ACQUIRE);
			if (cur >= from + n_slices + 4) break;
			if (atomic_load(&d->done)) break;
			usleep(5000);
		}
	}
	while (!atomic_load(&d->done)) {
		pthread_kill(d->pump, SIGUSR1);
		usleep(5000);
	}
	pthread_join(d->pump, NULL);
	for (int w = 0; w < 3000 && radio_acked(io, req, &res, &err) == 0; w += 10)
		usleep(10000);

	uint64_t end = __atomic_load_n(&d->ring->completed, __ATOMIC_ACQUIRE);
	uint64_t got = end > from ? end - from : 0;
	int nsamp = -1;
	if (got > 4) {
		uint64_t wn = (got - 2 < n_slices) ? (got - 2) : n_slices;
		size_t nbytes = (size_t)wn * SLICE_BYTES;
		uint32_t *buf = malloc(nbytes);
		if (!buf) {
			munmap(d->map, d->map_len);
			d->map = NULL;
			return -1;
		}
		for (uint64_t i = 0; i < wn; i++) {
			const uint8_t *p = d->slices + ((from + 2 + i) % d->n_slices) * SLICE_BYTES;
			memcpy((uint8_t *)buf + i * SLICE_BYTES, p, SLICE_BYTES);
		}
		if (out_path) {
			FILE *f = fopen(out_path, "wb");
			if (f) { fwrite(buf, 1, nbytes, f); fclose(f); }
		}
		if (out_words) *out_words = buf; else free(buf);
		nsamp = (int)(nbytes / 4u);
	}
	munmap(d->map, d->map_len);
	d->map = NULL;
	return nsamp;
}

/* Measure single-frequency complex DFT response (Goertzel-style direct correlation) in dB & phase */
static void dft_tone(const uint32_t *words, int n, double fs_hz, double f_hz, double *mag_db, double *phase_deg)
{
	if (n > 16384) n = 16384;
	double re = 0.0, im = 0.0;
	double w = -2.0 * M_PI * f_hz / fs_hz;
	double cw = cos(w), sw = sin(w);
	double cr = 1.0, ci = 0.0;
	for (int k = 0; k < n; k++) {
		double win = 0.5 - 0.5 * cos(2.0 * M_PI * k / (double)n);
		double x = (double)unpack_s14(words[k]) * win;
		double y = (double)unpack_s14(words[k] >> 16) * win;
		re += x * cr - y * ci;
		im += x * ci + y * cr;
		double ncr = cr * cw - ci * sw;
		ci = cr * sw + ci * cw;
		cr = ncr;
	}
	double mag = hypot(re, im) / ((double)n * 0.25);
	if (mag_db) *mag_db = 20.0 * log10(mag + 1e-12);
	if (phase_deg) *phase_deg = atan2(im, re) * (180.0 / M_PI);
}

/* Simple in-place radix-2 Cooley-Tukey FFT on ARM (for radar pulse compression & spectrum) */
static void fft_c64(double *re, double *im, int n, int inv)
{
	for (int i = 1, j = 0; i < n; i++) {
		int bit = n >> 1;
		for (; j & bit; bit >>= 1) j ^= bit;
		j ^= bit;
		if (i < j) {
			double tr = re[i]; re[i] = re[j]; re[j] = tr;
			double ti = im[i]; im[i] = im[j]; im[j] = ti;
		}
	}
	for (int len = 2; len <= n; len <<= 1) {
		double ang = (inv ? 2.0 : -2.0) * M_PI / (double)len;
		double wlen_r = cos(ang), wlen_i = sin(ang);
		for (int i = 0; i < n; i += len) {
			double wr = 1.0, wi = 0.0;
			for (int j = 0; j < len / 2; j++) {
				int u = i + j, v = i + j + len / 2;
				double vr = re[v] * wr - im[v] * wi;
				double vi = re[v] * wi + im[v] * wr;
				re[v] = re[u] - vr; im[v] = im[u] - vi;
				re[u] += vr;        im[u] += vi;
				double nwr = wr * wlen_r - wi * wlen_i;
				wi = wr * wlen_i + wi * wlen_r;
				wr = nwr;
			}
		}
	}
	if (inv) {
		for (int i = 0; i < n; i++) { re[i] /= n; im[i] /= n; }
	}
}

/* Full standalone 3-band radio bring-up (loads firmware via w1700k-sniffer load + brings up all 3 bands) */
static int do_bringup(struct dev *d, const struct radio_io *io, uint32_t bw)
{
	uint8_t ee[RADIO_EEPROM_BYTES];
	struct radio_err err = { "" };
	if (system("/usr/sbin/w1700k-sniffer load")) {
		fprintf(stderr, "w1700k-sniffer load failed\n");
		return -1;
	}
	FILE *f = fopen("/run/w1700k-sniffer/eeprom.bin", "rb");
	if (!f || fread(ee, 1, RADIO_EEPROM_BYTES, f) != RADIO_EEPROM_BYTES) {
		fprintf(stderr, "cannot read /run/w1700k-sniffer/eeprom.bin\n");
		if (f) fclose(f);
		return -1;
	}
	fclose(f);
	if (ioctl(d->fd, W1700K_SDR_ACQUIRE_HOST, 0) < 0 && errno != EBUSY) {
		perror("ACQUIRE_HOST");
		return -1;
	}
	struct radio_plan plan = {
		.lo_hz = 2442000000ull,
		.bw = bw,
		.filter_mhz = bw == 0 ? 20u : bw == 1 ? 40u : 80u,
		.lna = 2,
		.lpf = 5,
	};
	if (radio_bring_up(io, &plan, ee, &err)) {
		fprintf(stderr, "bringup: %s\n", err.text);
		return -1;
	}
	uint64_t b1_lo = 5180000000ull, b2_lo = 6105000000ull;
	if (radio_rf(io, MT7996_PROBE_CTL_RF_FILTER, 1, plan.filter_mhz, 0, NULL, &err) < 0 ||
	    radio_cmd(io, "setup1", RADIO_OP_SETUP, 1, (uint32_t)b1_lo, (uint32_t)(b1_lo >> 32), bw, 60000, &err) ||
	    radio_cmd(io, "capture1", RADIO_OP_CAPTURE, 1, bw, 0, 0, 60000, &err) ||
	    radio_rf(io, MT7996_PROBE_CTL_RF_FILTER, 2, plan.filter_mhz, 0, NULL, &err) < 0 ||
	    radio_cmd(io, "setup2", RADIO_OP_SETUP, 2, (uint32_t)b2_lo, (uint32_t)(b2_lo >> 32), bw, 60000, &err) ||
	    radio_cmd(io, "capture2", RADIO_OP_CAPTURE, 2, bw, 0, 0, 60000, &err) ||
	    radio_cmd(io, "select0", RADIO_OP_SELECT, 0, 0, 0, 0, 10000, &err)) {
		fprintf(stderr, "band 1/2 setup: %s\n", err.text);
		return -1;
	}
	uint32_t outs[MT7996_PROBE_CTL_RF_OUT_MAX] = { 0 };
	radio_rf(io, MT7996_PROBE_CTL_RF_LOCKS, 0, 0, 0, outs, &err);
	printf("bringup OK (bw=%u): locks = [%#x, %#x, %#x]\n", bw, outs[0], outs[1], outs[2]);
	return 0;
}

/* Check if WM is up; if not, run bringup automatically */
static int ensure_radio_up(struct dev *d, const struct radio_io *io, uint32_t bw)
{
	uint32_t magic = 0;
	if (!io->ctl(io->ctx, NULL, NULL, 0, WM_STATUS + WM_MAGIC_AT, &magic, 1) && magic == WM_MAGIC)
		return 0;
	return do_bringup(d, io, bw);
}

#endif
