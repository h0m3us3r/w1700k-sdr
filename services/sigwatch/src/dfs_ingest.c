// SPDX-License-Identifier: MIT
/*
 * Band-0 WF4 DFS / RDD background radar pulse ingest for w1700k-sigwatchd.
 *
 * Hardware mode (--dfs-dev /dev/w1700k-sdr):
 *   Reads the WM's lock-free patch-SRAM DFS/RDD ring at MT7996_PROBE_RDD_BASE (0x0090b580)
 *   through W1700K_SDR_CTL. The kernel's stream pump services CTL between capture sweeps, so
 *   this runs concurrently alongside w1700k-sniffd without touching CTL_BASE (0x0090f400) or
 *   disturbing Band 0 ICAP0 / Band 1-2 MAC monitoring.
 *
 * Stream/test mode (non-SDR fd such as FIFO / PTY / file where W1700K_SDR_CTL returns ENOTTY):
 *   Reads raw 16-byte little-endian records {w0, w1, meta, seq} in the exact same wire format
 *   as MT7996_PROBE_RDD_RING_BASE so host unit tests exercise the full decode + PRI classifier.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "hw/mt7996/probe_page.h"
#include "uapi/w1700k_sdr.h"
#include "sigwatch.h"

#define DFS_POLL_MS		50u
#define DFS_RETRY_MS		1000u
#define DFS_CTL_TIMEOUT_MS	500u
#define DFS_TEST_W0		0xccccddddu
#define DFS_TEST_W1		0xaaaabbbbu

static uint8_t freq_to_chan(uint16_t mhz)
{
	if (mhz >= 2412u && mhz <= 2472u)
		return (uint8_t)((mhz - 2407u) / 5u);
	if (mhz == 2484u)
		return 14u;
	if (mhz >= 5005u && mhz <= 5900u)
		return (uint8_t)((mhz - 5000u) / 5u);
	return 0u;
}

static uint32_t le32_at(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int sw_dfs_decode_raw(uint32_t w0, uint32_t w1, uint32_t meta, uint32_t seq,
		      uint64_t ts_ms, uint64_t wall_ms, struct sw_dfs_pulse *out)
{
	if (!out || (!w0 && !w1))
		return -1;
	memset(out, 0, sizeof(*out));
	out->ts_ms = ts_ms;
	out->wall_ms = wall_ms;
	out->seq = seq;
	out->w0 = w0;
	out->w1 = w1;
	out->ts_ticks = (w1 >> 6) & 0x03ffffffu;	/* 2.5 MHz = 0.4 us / tick */
	out->width_raw = (uint8_t)(w1 & 0x3fu);
	out->power_raw = (uint8_t)((w0 >> 24) & 0xffu);
	out->freq_mhz = (uint16_t)(meta & 0xffffu);
	out->channel = freq_to_chan(out->freq_mhz);
	out->rssi_dbm = (int8_t)((meta >> 16) & 0xffu);
	out->is_test_pulse = ((meta & MT7996_PROBE_RDD_META_TEST) != 0u ||
			      (w0 == DFS_TEST_W0 && w1 == DFS_TEST_W1)) ? 1u : 0u;
	out->is_5g = ((meta & MT7996_PROBE_RDD_META_5G) != 0u || out->freq_mhz >= 4000u) ? 1u : 0u;
	return 0;
}

static void sleep_ms_cancel(unsigned int ms, atomic_int *stopping)
{
	unsigned int elapsed = 0;

	while (elapsed < ms && !atomic_load(stopping)) {
		unsigned int step = ms - elapsed > 50u ? 50u : ms - elapsed;
		struct timespec ts = { .tv_sec = step / 1000u, .tv_nsec = (long)(step % 1000u) * 1000000L };

		nanosleep(&ts, NULL);
		elapsed += step;
	}
}

static int sdr_ctl_rw(int fd, const uint32_t *w_addr, const uint32_t *w_val, uint32_t w_cnt,
		      uint32_t r_addr, uint32_t *r_out, uint32_t r_cnt)
{
	struct w1700k_sdr_ctl c;

	if (w_cnt > W1700K_SDR_CTL_MAX || r_cnt > W1700K_SDR_CTL_MAX)
		return -EINVAL;
	memset(&c, 0, sizeof(c));
	c.timeout_ms = DFS_CTL_TIMEOUT_MS;
	c.count = w_cnt;
	for (uint32_t i = 0; i < w_cnt; i++) {
		c.address[i] = w_addr[i];
		c.value[i] = w_val[i];
	}
	c.read_address = r_addr;
	c.read_count = r_cnt;
	if (ioctl(fd, W1700K_SDR_CTL, &c) < 0)
		return -errno;
	if (r_out && r_cnt)
		memcpy(r_out, c.read, r_cnt * sizeof(uint32_t));
	return 0;
}

/* Fallback reader for FIFO / PTY / file streams in host unit tests. */
static void run_stream_mode(struct sw_dfs_thread *dt, int fd)
{
	struct sw_engine *e = dt->engine;
	uint8_t buf[16];
	size_t have = 0;
	uint32_t synth_seq = 1000u;

	if (isatty(fd)) {
		struct termios tio;

		if (tcgetattr(fd, &tio) == 0) {
			tio.c_iflag &= ~(unsigned)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
			tio.c_oflag &= ~(unsigned)OPOST;
			tio.c_lflag &= ~(unsigned)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
			tio.c_cflag &= ~(unsigned)(CSIZE | PARENB);
			tio.c_cflag |= CS8;
			tcsetattr(fd, TCSANOW, &tio);
		}
	}

	atomic_store(&e->dfs_connected, 1);
	if (dt->freq_mhz > 0)
		atomic_store(&e->dfs_freq_mhz, dt->freq_mhz);
	else
		atomic_store(&e->dfs_freq_mhz, 5260);
	atomic_store(&e->dfs_target_freq_mhz, dt->freq_mhz);
	atomic_store(&e->dfs_rssi_dbm, -70);

	while (!atomic_load(dt->stopping)) {
		int req_f = atomic_exchange(&e->dfs_req_freq, -1);

		if (req_f >= 0) {
			atomic_store(&e->dfs_target_freq_mhz, req_f);
			atomic_store(&e->dfs_freq_mhz, req_f > 0 ? req_f : 5260);
			atomic_fetch_add(&e->dfs_hops, 1u);
		}
		if (atomic_exchange(&e->dfs_req_test_pulse, 0)) {
			uint16_t f = (uint16_t)atomic_load(&e->dfs_freq_mhz);
			uint32_t meta = (uint32_t)f | ((uint32_t)(uint8_t)(int8_t)-65 << 16) |
					MT7996_PROBE_RDD_META_TEST | (f >= 4000u ? MT7996_PROBE_RDD_META_5G : 0u);
			struct sw_dfs_pulse p;

			if (sw_dfs_decode_raw(DFS_TEST_W0, DFS_TEST_W1, meta, ++synth_seq,
					      sw_now_ms(), sw_wall_ms(), &p) == 0)
				sw_engine_on_dfs(e, &p);
		}

		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int pr = poll(&pfd, 1, (int)DFS_POLL_MS);

		if (pr <= 0)
			continue;
		if (pfd.revents & (POLLERR | POLLNVAL))
			break;
		if (pfd.revents & POLLIN) {
			ssize_t n = read(fd, buf + have, sizeof(buf) - have);

			if (n < 0) {
				if (errno == EINTR || errno == EAGAIN)
					continue;
				break;
			}
			if (n == 0) {
				/* EOF on test file/pipe: stay connected until daemon stops so UI/tests can query. */
				sleep_ms_cancel(DFS_POLL_MS, dt->stopping);
				continue;
			}
			have += (size_t)n;
			if (have == sizeof(buf)) {
				struct sw_dfs_pulse p;
				uint32_t w0 = le32_at(buf + 0);
				uint32_t w1 = le32_at(buf + 4);
				uint32_t meta = le32_at(buf + 8);
				uint32_t seq = le32_at(buf + 12);

				have = 0;
				if (sw_dfs_decode_raw(w0, w1, meta, seq, sw_now_ms(), sw_wall_ms(), &p) == 0) {
					if (p.freq_mhz)
						atomic_store(&e->dfs_freq_mhz, (int)p.freq_mhz);
					atomic_store(&e->dfs_rssi_dbm, (int)p.rssi_dbm);
					sw_engine_on_dfs(e, &p);
				}
			}
		} else if (pfd.revents & POLLHUP) {
			sleep_ms_cancel(DFS_POLL_MS, dt->stopping);
		}
	}
	atomic_store(&e->dfs_connected, 0);
}

static void drain_hw_ring(struct sw_engine *e, int fd, uint32_t *rd_idx, uint32_t wr_idx)
{
	uint32_t rd = *rd_idx & (MT7996_PROBE_RDD_RING_SLOTS - 1u);
	uint32_t wr = wr_idx & (MT7996_PROBE_RDD_RING_SLOTS - 1u);

	while (rd != wr) {
		uint32_t contig = wr > rd ? (wr - rd) : (MT7996_PROBE_RDD_RING_SLOTS - rd);
		/* 4 words per slot, 64 words max per CTL ioctl => up to 16 slots per read. */
		if (contig > 16u)
			contig = 16u;
		uint32_t words[64];
		uint32_t addr = MT7996_PROBE_RDD_RING_BASE + rd * MT7996_PROBE_RDD_REC_BYTES;

		if (sdr_ctl_rw(fd, NULL, NULL, 0, addr, words, contig * 4u) != 0)
			break;
		uint64_t now_ms = sw_now_ms();
		uint64_t wall_ms = sw_wall_ms();

		for (uint32_t i = 0; i < contig; i++) {
			struct sw_dfs_pulse p;

			if (sw_dfs_decode_raw(words[4u * i + 0u], words[4u * i + 1u],
					      words[4u * i + 2u], words[4u * i + 3u],
					      now_ms, wall_ms, &p) == 0)
				sw_engine_on_dfs(e, &p);
		}
		rd = (rd + contig) & (MT7996_PROBE_RDD_RING_SLOTS - 1u);
	}
	if (rd != *rd_idx) {
		uint32_t wa[1] = { MT7996_PROBE_RDD_RD_IDX };
		uint32_t wv[1] = { rd };

		if (sdr_ctl_rw(fd, wa, wv, 1, 0, NULL, 0) == 0)
			*rd_idx = rd;
	}
}

static void *dfs_thread_main(void *arg)
{
	struct sw_dfs_thread *dt = arg;
	struct sw_engine *e = dt->engine;
	uint32_t target_freq = dt->freq_mhz > 0 ? (uint32_t)dt->freq_mhz : 0u;
	uint32_t dwell_ms = dt->dwell_ms >= 50 ? (uint32_t)dt->dwell_ms : 500u;

	atomic_store(&e->dfs_target_freq_mhz, (int)target_freq);
	atomic_store(&e->dfs_rssi_dbm, -128);

	while (!atomic_load(dt->stopping)) {
		int fd = open(dt->dev, O_RDWR | O_CLOEXEC | O_NONBLOCK);

		if (fd < 0) {
			/* Fallback read-only open for test files/FIFOs. */
			fd = open(dt->dev, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
		}
		if (fd < 0) {
			atomic_store(&e->dfs_connected, 0);
			sleep_ms_cancel(DFS_RETRY_MS, dt->stopping);
			continue;
		}

		uint32_t hdr[MT7996_PROBE_RDD_HDR_WORDS];
		int rc = sdr_ctl_rw(fd, NULL, NULL, 0, MT7996_PROBE_RDD_BASE, hdr, MT7996_PROBE_RDD_HDR_WORDS);

		if (rc == -ENOTTY || rc == -EINVAL) {
			run_stream_mode(dt, fd);
			close(fd);
			break;
		}
		if (rc != 0) {
			atomic_store(&e->dfs_connected, 0);
			close(fd);
			sleep_ms_cancel(DFS_RETRY_MS, dt->stopping);
			continue;
		}

		int armed = 0;
		uint32_t rd_idx = 0;

		while (!atomic_load(dt->stopping)) {
			rc = sdr_ctl_rw(fd, NULL, NULL, 0, MT7996_PROBE_RDD_BASE, hdr, MT7996_PROBE_RDD_HDR_WORDS);
			if (rc != 0) {
				atomic_store(&e->dfs_connected, 0);
				armed = 0;
				break;
			}
			if (hdr[0] != MT7996_PROBE_RDD_MAGIC_VAL) {
				/* WM not loaded yet or firmware predates RDD1 ring. */
				atomic_store(&e->dfs_connected, 0);
				armed = 0;
				sleep_ms_cancel(DFS_RETRY_MS, dt->stopping);
				continue;
			}

			int req_f = atomic_exchange(&e->dfs_req_freq, -1);

			if (req_f >= 0) {
				target_freq = (uint32_t)req_f;
				atomic_store(&e->dfs_target_freq_mhz, req_f);
				if (armed) {
					uint32_t wa[1] = { MT7996_PROBE_RDD_FREQ_MHZ };
					uint32_t wv[1] = { target_freq };

					(void)sdr_ctl_rw(fd, wa, wv, 1, 0, NULL, 0);
				}
			}

			uint32_t en = hdr[1];
			uint32_t state = hdr[6];

			if (!armed || !(en & MT7996_PROBE_RDD_EN_ON) || state == MT7996_PROBE_RDD_ST_OFF) {
				uint32_t wa[3] = {
					MT7996_PROBE_RDD_FREQ_MHZ,
					MT7996_PROBE_RDD_DWELL_MS,
					MT7996_PROBE_RDD_ENABLE,
				};
				uint32_t wv[3] = { target_freq, dwell_ms, MT7996_PROBE_RDD_EN_ON };

				if (sdr_ctl_rw(fd, wa, wv, 3, 0, NULL, 0) == 0) {
					rd_idx = hdr[4] & (MT7996_PROBE_RDD_RING_SLOTS - 1u);
					armed = 1;
				}
				sleep_ms_cancel(DFS_POLL_MS, dt->stopping);
				continue;
			}

			if (state == MT7996_PROBE_RDD_ST_RUNNING) {
				atomic_store(&e->dfs_connected, 1);
				atomic_store(&e->dfs_freq_mhz, (int)(hdr[7] & 0xffffu));
				atomic_store(&e->dfs_rssi_dbm, (int)(int8_t)((hdr[8] >> 24) & 0xffu));
				atomic_store(&e->dfs_hops, hdr[11]);

				if (atomic_exchange(&e->dfs_req_test_pulse, 0)) {
					uint32_t wa[1] = { MT7996_PROBE_RDD_ENABLE };
					uint32_t wv[1] = { MT7996_PROBE_RDD_EN_ON | MT7996_PROBE_RDD_EN_TEST_PULSE };

					(void)sdr_ctl_rw(fd, wa, wv, 1, 0, NULL, 0);
				}

				uint32_t wr_idx = hdr[5] & (MT7996_PROBE_RDD_RING_SLOTS - 1u);

				if (wr_idx != rd_idx)
					drain_hw_ring(e, fd, &rd_idx, wr_idx);
			} else {
				atomic_store(&e->dfs_connected, 0);
			}

			sleep_ms_cancel(DFS_POLL_MS, dt->stopping);
		}

		/* Cleanly disarm WF4 on daemon shutdown so Die 0 k=4 powers down. */
		if (armed && atomic_load(dt->stopping)) {
			uint32_t wa[1] = { MT7996_PROBE_RDD_ENABLE };
			uint32_t wv[1] = { 0u };

			(void)sdr_ctl_rw(fd, wa, wv, 1, 0, NULL, 0);
		}
		close(fd);
		if (!atomic_load(dt->stopping))
			sleep_ms_cancel(DFS_RETRY_MS, dt->stopping);
	}

	atomic_store(&e->dfs_connected, 0);
	return NULL;
}

int sw_dfs_start(struct sw_dfs_thread *dt, struct sw_engine *e, const char *dev,
		 int freq_mhz, int dwell_ms, atomic_int *stopping)
{
	memset(dt, 0, sizeof(*dt));
	dt->engine = e;
	snprintf(dt->dev, sizeof(dt->dev), "%s", dev && dev[0] ? dev : "/dev/w1700k-sdr");
	dt->freq_mhz = freq_mhz;
	dt->dwell_ms = dwell_ms > 0 ? dwell_ms : 500;
	dt->stopping = stopping;
	if (pthread_create(&dt->tid, NULL, dfs_thread_main, dt) != 0)
		return -1;
	dt->started = 1;
	return 0;
}

void sw_dfs_stop(struct sw_dfs_thread *dt)
{
	if (!dt || !dt->started)
		return;
	pthread_join(dt->tid, NULL);
	dt->started = 0;
}
