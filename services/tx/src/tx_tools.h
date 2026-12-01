/* SPDX-License-Identifier: MIT
 * Full-duplex ARM + DSP RF tools and compatible SDR TX network server.
 */
#ifndef TX_TOOLS_H
#define TX_TOOLS_H

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include "radio_tx_hal.h"

/* Helper: detect current RX capture sample rate (40 MHz at BW20, 80 MHz at BW40, 160 MHz at BW80) */
static double detect_rx_fs(const struct radio_io *io, uint32_t band)
{
	uint32_t mux = 0;
	if (!r32(io, 0x830ad448u + (band << 20), &mux)) {
		uint32_t m = (mux >> 16) & 3u;
		return (double)(40000000u << (3u - m));
	}
	return 40e6;
}

/* =========================================================================
 * 1. BENCH: DSP vs WM vs MEM_DMA (DSP0/1/2) vs Host CTL streaming
 * ========================================================================= */
static int cmd_bench(const struct radio_io *io, uint32_t band)
{
	if (wm_unlock(io) || stage_wm_helper(io) || dsp_boot_tx(io, band))
		return -1;
	uint32_t dtcm = MT7996_DSP_MCU_DTCM(band);

	w32(io, dtcm + 0x0cu, 0x8308fc08u);
	w32(io, dtcm + 0x10u, 0x00000c00u);
	w32(io, dtcm + 0x60u, 8192u);
	w32(io, dtcm + 0x08u, DSP_CMD_BENCH);
	usleep(100000);
	uint32_t sw_cyc = 0, buf_cyc = 0, paced_cyc = 0;
	r32(io, dtcm + 0x64u, &sw_cyc);
	r32(io, dtcm + 0x68u, &buf_cyc);
	r32(io, dtcm + 0x6cu, &paced_cyc);
	printf("DSP%u (640 MHz) -> BN+0xfc08 (8192 samples):\n", band);
	printf("  unrolled sw:       %u cyc (%.2f cyc/samp -> %.3f Msps)\n",
	       sw_cyc, sw_cyc / 8192.0, 640.0 / (sw_cyc / 8192.0));
	printf("  DTCM lw + reg sw:  %u cyc (%.2f cyc/samp -> %.3f Msps)\n",
	       buf_cyc, buf_cyc / 8192.0, 640.0 / (buf_cyc / 8192.0));
	printf("  rdcycle paced:     %u cyc (%.2f cyc/samp -> %.3f Msps)\n",
	       paced_cyc, paced_cyc / 8192.0, 640.0 / (paced_cyc / 8192.0));

	uint32_t wm_cyc = 0;
	if (!wm_call(io, WM_HELPER_CODE_ADDR, 2u, 0x8308fc08u + (band << 20), 8192u, &wm_cyc) && wm_cyc > 0) {
		printf("WM (720 MHz) -> 0x%08x (8192 samples):\n", 0x8308fc08u + (band << 20));
		printf("  unrolled sw:       %u cyc (%.2f cyc/samp -> %.3f Msps)\n",
		       wm_cyc, wm_cyc / 8192.0, 720.0 / (wm_cyc / 8192.0));
	}

	printf("MEM_DMA 4096 B (ULM1 patch SRAM -> DSP0/1/2 DTCM):\n");
	for (uint32_t b = 0; b < 3; b++) {
		uint32_t dst = MT7996_DSP_MCU_DTCM(b) + 0x1000u;
		uint32_t cyc = 0;
		if (!wm_call(io, WM_HELPER_CODE_ADDR, 3u, dst, 4096u, &cyc) && !(cyc & 0x80000000u) && cyc > 0) {
			double us = (double)cyc / 720.0;
			printf("  -> DSP%u DTCM: %u cyc (%.2f us -> %.1f MB/s = %.1f Msps)\n",
			       b, cyc, us, 4096.0 / us, 1024.0 / us);
		}
	}

	static uint32_t dummy[WM_HELPER_MAX_WORDS];
	for (unsigned i = 0; i < WM_HELPER_MAX_WORDS; i++) dummy[i] = 0x00000c00u;
	double t0 = now_sec();
	unsigned bursts = 32;
	for (unsigned i = 0; i < bursts; i++)
		if (fast_write_words(io, dtcm + 0x100u, dummy, WM_HELPER_MAX_WORDS)) return -1;
	double dt = now_sec() - t0;
	double nwords = (double)bursts * WM_HELPER_MAX_WORDS;
	printf("Host CTL -> Patch SRAM -> WM memcpy -> DSP%u DTCM (%.1f KiB):\n", band, nwords * 4.0 / 1024.0);
	printf("  32-bit IQ:  %.3f Msps (%.2f MB/s)\n", nwords / dt / 1e6, nwords * 4.0 / dt / 1e6);
	printf("  8-bit x2:   %.3f Msps (packed cs8 via PLAY_RING_I8)\n", 2.0 * nwords / dt / 1e6);
	return 0;
}

/* =========================================================================
 * 2. AUTOCAL: Closed-Loop ARM+DSP TX LO Leakage & IQ Imbalance Calibrator
 * ========================================================================= */
static int cmd_autocal(struct dev *d, const struct radio_io *io, uint32_t band, double freq_mhz)
{
	if (wm_unlock(io) || stage_wm_helper(io) || dsp_boot_tx(io, band)) return -1;
	if (freq_mhz > 0.0) {
		struct radio_err err = { "" };
		uint64_t hz = (uint64_t)llround(freq_mhz * 1e6);
		radio_rf(io, MT7996_PROBE_CTL_RF_TUNE, band, (uint32_t)hz, (uint32_t)(hz >> 32), NULL, &err);
	}
	double fs_rx = detect_rx_fs(io, band);
	uint32_t dtcm = MT7996_DSP_MCU_DTCM(band);

	adie_loopback_enable(io, band);
	tx_dfe_arm(io, band, 0x1u, 0x00000c00u, 0);

	/* Run DSP LIVE_NCO at +1.250 MHz @ 5.000 Msps (period = 128, zero slip!) */
	double fs_tx = 5.0e6, f_tone = 1.25e6;
	int32_t i_bias = 0, q_bias = -1024, gq = 16384, pq = 0;
	w32(io, dtcm + 0x0cu, 0x8308fc08u);
	w32(io, dtcm + 0x10u, 0x00000c00u);
	w32(io, dtcm + 0x14u, 128u); /* 5.000 Msps */
	w32(io, dtcm + 0x30u, (uint32_t)i_bias);
	w32(io, dtcm + 0x34u, (uint32_t)q_bias);
	w32(io, dtcm + 0x38u, (uint32_t)gq);
	w32(io, dtcm + 0x3cu, (uint32_t)pq);
	w32(io, dtcm + 0x40u, 600u);
	w32(io, dtcm + 0x44u, (uint32_t)llround((f_tone / fs_tx) * 4294967296.0));
	w32(io, dtcm + 0x08u, DSP_CMD_LIVE_NCO);

	auto_measure:;
	double sig_db = 0, img_db = 0, dc_db = 0;
	uint32_t *buf = NULL;
	int n = rx_capture_buf(d, io, band, 8, &buf, NULL);
	if (n < 4096) goto out;
	dft_tone(buf, n, fs_rx, +f_tone, &sig_db, NULL);
	dft_tone(buf, n, fs_rx, -f_tone, &img_db, NULL);
	dft_tone(buf, n, fs_rx, 0.0,     &dc_db,  NULL);
	free(buf);
	printf("AUTOCAL Band %u (fs_rx=%.0f Msps, f_tone=+1.25 MHz, loopback ePA OFF):\n", band, fs_rx / 1e6);
	printf("  BEFORE: Sig=%+.1f dB | IMRR=%.1f dB | LO/DC=%+.1f dBc  (ib=%d qb=%d gq=%d pq=%d)\n",
	       sig_db, sig_db - img_db, dc_db - sig_db, i_bias, q_bias, gq, pq);

	/* Phase 1: Optimize IQ Gain & Phase (coordinate descent on IMRR) */
	int steps_iq[4] = { 256, 64, 16, 4 };
	double best_img = img_db;
	for (int s = 0; s < 4 && !g_stop; s++) {
		int step = steps_iq[s];
		for (int axis = 0; axis < 2; axis++) {
			for (int dir = -1; dir <= 1; dir += 2) {
				int32_t tgq = gq + (axis == 0 ? dir * step : 0);
				int32_t tpq = pq + (axis == 1 ? dir * step : 0);
				w32(io, dtcm + 0x38u, (uint32_t)tgq);
				w32(io, dtcm + 0x3cu, (uint32_t)tpq);
				usleep(5000);
				buf = NULL;
				n = rx_capture_buf(d, io, band, 8, &buf, NULL);
				if (n < 4096) continue;
				double im = 0;
				dft_tone(buf, n, fs_rx, -f_tone, &im, NULL);
				free(buf);
				if (im < best_img - 0.15) {
					best_img = im;
					gq = tgq; pq = tpq;
				} else {
					w32(io, dtcm + 0x38u, (uint32_t)gq);
					w32(io, dtcm + 0x3cu, (uint32_t)pq);
				}
			}
		}
	}

	/* Phase 2: Optimize DC/LO Leakage (i_bias, q_bias) */
	int steps_dc[4] = { 16, 4, 2, 1 };
	double best_dc = dc_db;
	for (int s = 0; s < 4 && !g_stop; s++) {
		int step = steps_dc[s];
		for (int axis = 0; axis < 2; axis++) {
			for (int dir = -1; dir <= 1; dir += 2) {
				int32_t tib = i_bias + (axis == 0 ? dir * step : 0);
				int32_t tqb = q_bias + (axis == 1 ? dir * step : 0);
				w32(io, dtcm + 0x30u, (uint32_t)tib);
				w32(io, dtcm + 0x34u, (uint32_t)tqb);
				usleep(5000);
				buf = NULL;
				n = rx_capture_buf(d, io, band, 8, &buf, NULL);
				if (n < 4096) continue;
				double dc = 0;
				dft_tone(buf, n, fs_rx, 0.0, &dc, NULL);
				free(buf);
				if (dc < best_dc - 0.2) {
					best_dc = dc;
					i_bias = tib; q_bias = tqb;
				} else {
					w32(io, dtcm + 0x30u, (uint32_t)i_bias);
					w32(io, dtcm + 0x34u, (uint32_t)q_bias);
				}
			}
		}
	}

	/* Final verification capture */
	buf = NULL;
	n = rx_capture_buf(d, io, band, 16, &buf, NULL);
	if (n >= 4096) {
		dft_tone(buf, n, fs_rx, +f_tone, &sig_db, NULL);
		dft_tone(buf, n, fs_rx, -f_tone, &img_db, NULL);
		dft_tone(buf, n, fs_rx, 0.0,     &dc_db,  NULL);
		free(buf);
	}
	printf("  AFTER:  Sig=%+.1f dB | IMRR=%.1f dB | LO/DC=%+.1f dBc  (ib=%d qb=%d gq=%d pq=%d)\n",
	       sig_db, sig_db - img_db, dc_db - sig_db, i_bias, q_bias, gq, pq);
	printf("  CLI args: --i-trim %d --q-trim %d --iq-gain %d --iq-phase %d\n",
	       i_bias, q_bias + 1024, gq, pq);
	(void)&&auto_measure;
out:
	w32(io, dtcm + 0x08u, DSP_CMD_IDLE);
	tx_dfe_disarm(io, band);
	adie_loopback_disable(io, band);
	return 0;
}

/* =========================================================================
 * 3. VNA: Full-Duplex Vector Loopback S21 / Frequency Response Sweeper
 * ========================================================================= */
static int cmd_vna(struct dev *d, const struct radio_io *io, uint32_t band,
		   double f0_khz, double f1_khz, int steps)
{
	if (wm_unlock(io) || stage_wm_helper(io) || dsp_boot_tx(io, band)) return -1;
	double fs_rx = detect_rx_fs(io, band);
	uint32_t dtcm = MT7996_DSP_MCU_DTCM(band);

	adie_loopback_enable(io, band);
	tx_dfe_arm(io, band, 0x1u, 0x00000c00u, 0);

	double fs_tx = 16.0e6;
	w32(io, dtcm + 0x0cu, 0x8308fc08u);
	w32(io, dtcm + 0x10u, 0x00000c00u);
	w32(io, dtcm + 0x14u, 40u); /* 16.000 Msps PLAY_LOOP */

	printf("VNA Loopback Sweep — Band %u (fs_tx=16.0 Msps, fs_rx=%.0f Msps, ePA OFF):\n", band, fs_rx / 1e6);
	printf("  %9s | %8s | %8s | %9s | %10s\n", "Freq(MHz)", "Mag(dB)", "IMRR(dB)", "ZOH(dBc)", "Phase(deg)");
	printf("  ----------+----------+----------+-----------+-----------\n");

	uint32_t wf[1024];
	for (int k = 0; k < steps && !g_stop; k++) {
		double f_khz = (steps == 1) ? f0_khz : f0_khz + (f1_khz - f0_khz) * (double)k / (double)(steps - 1);
		if (fabs(f_khz) < 200.0) f_khz = (f_khz >= 0 ? 250.0 : -250.0);
		double f_hz = f_khz * 1e3;
		/* Snap to exact bin of 1024-sample buffer @ 16 Msps (15.625 kHz spacing) for zero spectral leakage */
		int bin = (int)llround(f_hz / (fs_tx / 1024.0));
		double f_exact = bin * (fs_tx / 1024.0);
		for (int i = 0; i < 1024; i++) {
			double ph = 2.0 * M_PI * (double)bin * (double)i / 1024.0;
			wf[i] = pack_sample((int32_t)llround(500.0 * cos(ph)), (int32_t)llround(500.0 * sin(ph)), 0, 0);
		}
		w32(io, dtcm + 0x08u, DSP_CMD_IDLE);
		fast_write_words(io, dtcm + DSP_TX_BUF_OFFSET, wf, 1024);
		w32(io, dtcm + 0x18u, 1024u);
		w32(io, dtcm + 0x08u, DSP_CMD_PLAY_LOOP);

		uint32_t *buf = NULL;
		int n = rx_capture_buf(d, io, band, 8, &buf, NULL);
		if (n >= 4096) {
			double sig_db = 0, img_db = 0, zoh_db = 0, ph_deg = 0;
			double f_zoh = (f_exact > 0) ? (f_exact - fs_tx) : (f_exact + fs_tx);
			dft_tone(buf, n, fs_rx, f_exact, &sig_db, &ph_deg);
			dft_tone(buf, n, fs_rx, -f_exact, &img_db, NULL);
			dft_tone(buf, n, fs_rx, f_zoh, &zoh_db, NULL);
			printf("  %+9.3f | %+8.2f | %8.1f | %+9.1f | %+10.1f\n",
			       f_exact / 1e6, sig_db, sig_db - img_db, zoh_db - sig_db, ph_deg);
			free(buf);
		}
	}

	w32(io, dtcm + 0x08u, DSP_CMD_IDLE);
	tx_dfe_disarm(io, band);
	adie_loopback_disable(io, band);
	return 0;
}

/* =========================================================================
 * 4. RADAR: Full-Duplex FMCW Pulse-Compression Dechirp Engine
 * ========================================================================= */
static int cmd_radar(struct dev *d, const struct radio_io *io, uint32_t band, double bw_khz, unsigned len)
{
	if (wm_unlock(io) || stage_wm_helper(io) || dsp_boot_tx(io, band)) return -1;
	double fs_rx = detect_rx_fs(io, band);
	uint32_t dtcm = MT7996_DSP_MCU_DTCM(band);

	adie_loopback_enable(io, band);
	tx_dfe_arm(io, band, 0x1u, 0x00000c00u, 0);

	/* On-DSP continuous FMCW chirp @ 5.000 Msps (period=128, zero slip!), sweep [-bw/2, +bw/2] */
	double fs_tx = 5.0e6;
	if (bw_khz > 4400.0) bw_khz = 4400.0;
	double f0_hz = -0.5 * bw_khz * 1e3;
	double f1_hz = +0.5 * bw_khz * 1e3;
	if (len < 256 || len > 8192) len = 1024;
	int32_t f0_inc = (int32_t)llround((f0_hz / fs_tx) * 4294967296.0);
	int32_t df_inc = (int32_t)llround(((f1_hz - f0_hz) / (double)len / fs_tx) * 4294967296.0);

	w32(io, dtcm + 0x0cu, 0x8308fc08u);
	w32(io, dtcm + 0x10u, 0x00000c00u);
	w32(io, dtcm + 0x14u, 128u); /* 5.000 Msps */
	w32(io, dtcm + 0x30u, 0);
	w32(io, dtcm + 0x34u, (uint32_t)-1024);
	w32(io, dtcm + 0x38u, 16384u);
	w32(io, dtcm + 0x3cu, 0);
	w32(io, dtcm + 0x40u, 600u);
	w32(io, dtcm + 0x44u, (uint32_t)f0_inc);
	w32(io, dtcm + 0x48u, (uint32_t)df_inc);
	w32(io, dtcm + 0x4cu, len);
	w32(io, dtcm + 0x50u, 0u); /* sawtooth chirp */
	w32(io, dtcm + 0x08u, DSP_CMD_MOD_FMCW);

	uint32_t *buf = NULL;
	int n = rx_capture_buf(d, io, band, 24, &buf, NULL);
	uint32_t sweeps = 0;
	r32(io, dtcm + 0x5cu, &sweeps);

	w32(io, dtcm + 0x08u, DSP_CMD_IDLE);
	tx_dfe_disarm(io, band);
	adie_loopback_disable(io, band);

	if (n < 16384 || !buf) { free(buf); return -1; }

	/* Matched-filter pulse compression via radix-2 FFT on ARM (N = 16384 RX samples) */
	int N = 16384;
	double *rx_r = calloc(N, sizeof(double)), *rx_i = calloc(N, sizeof(double));
	double *ref_r = calloc(N, sizeof(double)), *ref_i = calloc(N, sizeof(double));
	double mean_r = 0, mean_i = 0;
	for (int i = 0; i < N; i++) {
		rx_r[i] = unpack_s14(buf[i]);
		rx_i[i] = unpack_s14(buf[i] >> 16);
		mean_r += rx_r[i]; mean_i += rx_i[i];
	}
	mean_r /= N; mean_i /= N;
	for (int i = 0; i < N; i++) { rx_r[i] -= mean_r; rx_i[i] -= mean_i; }

	/* Synthesize single reference chirp at fs_rx (duration = len / fs_tx) */
	double T = (double)len / fs_tx;
	int M = (int)llround(T * fs_rx);
	if (M > N / 2) M = N / 2;
	for (int i = 0; i < M; i++) {
		double t = (double)i / fs_rx;
		double win = 0.54 - 0.46 * cos(2.0 * M_PI * i / (double)(M - 1)); /* Hamming sidelobe suppression */
		double ph = 2.0 * M_PI * (f0_hz * t + 0.5 * (f1_hz - f0_hz) * t * t / T);
		ref_r[i] = win * cos(ph);
		ref_i[i] = win * sin(ph);
	}
	fft_c64(rx_r, rx_i, N, 0);
	fft_c64(ref_r, ref_i, N, 0);
	/* Cross-correlation: IFFT(RX * conj(REF)) */
	for (int i = 0; i < N; i++) {
		double ar = rx_r[i], ai = rx_i[i], br = ref_r[i], bi = -ref_i[i];
		rx_r[i] = ar * br - ai * bi;
		rx_i[i] = ar * bi + ai * br;
	}
	fft_c64(rx_r, rx_i, N, 1);

	/* Find peak compressed pulse & measure PSLR and -3 dB pulse width */
	double pk_val = 0; int pk_idx = 0;
	double *mag = malloc(N * sizeof(double));
	for (int i = 0; i < N; i++) {
		mag[i] = hypot(rx_r[i], rx_i[i]);
		if (mag[i] > pk_val) { pk_val = mag[i]; pk_idx = i; }
	}
	/* Measure -3 dB width around pk_idx and highest sidelobe (12..M/2 samples away, excluding next period!) */
	int w3 = 0;
	for (int k = -20; k <= 20; k++)
		if (mag[(pk_idx + k + N) % N] >= pk_val * 0.7071) w3++;
	double sl_max = 0, noise_sum = 0; int ncnt = 0;
	for (int k = 16; k < M - 16; k++) {
		double v = mag[(pk_idx + k) % N];
		if (v > sl_max) sl_max = v;
		noise_sum += v * v; ncnt++;
	}
	double pslr = 20.0 * log10((pk_val + 1e-12) / (sl_max + 1e-12));
	double snr = 20.0 * log10((pk_val + 1e-12) / (sqrt(noise_sum / ncnt) + 1e-12));
	double dt_ns = (double)w3 / fs_rx * 1e9;
	double dr_m = 3e8 / (2.0 * bw_khz * 1e3);

	printf("FMCW RADAR Pulse Compression — Band %u (BW=%.1f MHz, T=%.1f us, %u DSP sweeps, ePA OFF):\n",
	       band, bw_khz / 1e3, T * 1e6, sweeps);
	printf("  Compressed Peak SNR:   +%.1f dB (processing gain ~%.1f dB)\n", snr, 10.0 * log10(bw_khz * 1e3 * T));
	printf("  Peak-to-Sidelobe PSLR: %.1f dB (Hamming-weighted)\n", pslr);
	printf("  -3 dB Pulse Width:     %d RX samples (%.1f ns) | Theoretical range res: %.1f m\n", w3, dt_ns, dr_m);

	free(mag); free(rx_r); free(rx_i); free(ref_r); free(ref_i); free(buf);
	return 0;
}

/* =========================================================================
 * 5. RELAY: Full-Duplex ARM+DSP Cross-Band GFSK Digital Transponder Demo
 * ========================================================================= */
static int demod_gfsk_packet(const uint32_t *words, int n, double fs_rx, double bitrate_hz,
			     const char *sync_prefix, char *out_text, int max_bytes)
{
	int sps = (int)llround(fs_rx / bitrate_hz);
	if (sps < 4 || n < sps * 64) return -1;
	double mean_r = 0, mean_i = 0;
	for (int i = 0; i < n; i++) { mean_r += unpack_s14(words[i]); mean_i += unpack_s14(words[i] >> 16); }
	mean_r /= n; mean_i /= n;

	/* Simple moving-average LPF (boxcar = sps/2) + FM discriminator */
	int wlen = sps / 2;
	double *ir = calloc(n, sizeof(double)), *iq = calloc(n, sizeof(double));
	double sr = 0, si = 0;
	for (int i = 0; i < n; i++) {
		double r = unpack_s14(words[i]) - mean_r, q = unpack_s14(words[i] >> 16) - mean_i;
		sr += r; si += q;
		if (i >= wlen) {
			sr -= (unpack_s14(words[i - wlen]) - mean_r);
			si -= (unpack_s14(words[i - wlen] >> 16) - mean_i);
		}
		ir[i] = sr; iq[i] = si;
	}
	double *df = calloc(n, sizeof(double));
	for (int i = 1; i < n; i++) {
		double re = ir[i] * ir[i - 1] + iq[i] * iq[i - 1];
		double im = iq[i] * ir[i - 1] - ir[i] * iq[i - 1];
		df[i] = atan2(im, re);
	}
	free(ir); free(iq);

	/* Find best bit timing phase (0..sps-1) by max average |df| */
	int best_off = 0; double best_eye = 0;
	int nbits = (n - sps) / sps;
	for (int o = 0; o < sps; o++) {
		double acc = 0;
		for (int b = 1; b < nbits; b++) acc += fabs(df[b * sps + o]);
		if (acc > best_eye) { best_eye = acc; best_off = o; }
	}
	uint8_t *bits = malloc((size_t)nbits);
	size_t plen = strlen(sync_prefix);
	for (int pol = 0; pol < 2; pol++) {
		for (int b = 0; b < nbits; b++)
			bits[b] = ((df[b * sps + best_off] > 0.0) ^ pol) ? 1 : 0;
		for (int pos = 0; pos + (int)(max_bytes * 8) <= nbits; pos++) {
			int match = 1;
			for (size_t k = 0; k < plen && match; k++) {
				uint8_t byte = 0;
				for (int j = 0; j < 8; j++) byte = (uint8_t)((byte << 1) | bits[pos + (int)k * 8 + j]);
				if (byte != (uint8_t)sync_prefix[k]) match = 0;
			}
			if (match) {
				for (int k = 0; k < max_bytes; k++) {
					uint8_t byte = 0;
					for (int j = 0; j < 8; j++) byte = (uint8_t)((byte << 1) | bits[pos + k * 8 + j]);
					out_text[k] = (char)byte;
				}
				out_text[max_bytes] = '\0';
				free(df);
				free(bits);
				return 0;
			}
		}
	}
	free(df);
	free(bits);
	return -1;
}

static int cmd_relay(struct dev *d, const struct radio_io *io, uint32_t band_a, uint32_t band_b, const char *msg)
{
	if (wm_unlock(io) || stage_wm_helper(io) || dsp_boot_tx(io, band_a) || dsp_boot_tx(io, band_b))
		return -1;

	/* Pad/format 32-byte packet starting with "W1700K:" */
	char pkt[33];
	memset(pkt, ' ', 32); pkt[32] = '\0';
	snprintf(pkt, 33, "W1700K:%s", msg);
	for (int i = 0; i < 32; i++) if (pkt[i] == '\0') pkt[i] = ' ';

	uint32_t words[8];
	memcpy(words, pkt, 32);

	/* Step 1: On-DSP GFSK TX on Band A (1 Mbps @ 5.000 Msps, sps=5, dev=250 kHz), ARM RX & demodulate */
	double fs_a = detect_rx_fs(io, band_a);
	uint32_t dtcm_a = MT7996_DSP_MCU_DTCM(band_a);
	adie_loopback_enable(io, band_a);
	tx_dfe_arm(io, band_a, 0x1u, 0x00000c00u, 0);
	fast_write_words(io, dtcm_a + DSP_TX_BUF_OFFSET, words, 8);
	w32(io, dtcm_a + 0x0cu, 0x8308fc08u);
	w32(io, dtcm_a + 0x10u, 0x00000c00u);
	w32(io, dtcm_a + 0x14u, 128u); /* 5.000 Msps (zero slip!) */
	w32(io, dtcm_a + 0x30u, 0);
	w32(io, dtcm_a + 0x34u, (uint32_t)-1024);
	w32(io, dtcm_a + 0x38u, 16384u);
	w32(io, dtcm_a + 0x3cu, 0);
	w32(io, dtcm_a + 0x40u, 600u);
	w32(io, dtcm_a + 0x44u, 0); /* baseband */
	w32(io, dtcm_a + 0x4cu, 5u); /* sps=5 -> exact 1.000 Mbps @ 5.000 Msps */
	w32(io, dtcm_a + 0x50u, (uint32_t)llround((250e3 / 5e6) * 4294967296.0));
	w32(io, dtcm_a + 0x54u, 256u); /* 32 bytes = 256 bits */
	w32(io, dtcm_a + 0x58u, 1u);   /* loop */
	w32(io, dtcm_a + 0x08u, DSP_CMD_MOD_GFSK);

	uint32_t *buf_a = NULL;
	int na = rx_capture_buf(d, io, band_a, 16, &buf_a, NULL);
	w32(io, dtcm_a + 0x08u, DSP_CMD_IDLE);
	tx_dfe_disarm(io, band_a);
	adie_loopback_disable(io, band_a);

	char rx_a[33] = { 0 };
	int ok_a = (na > 0 && buf_a) ? demod_gfsk_packet(buf_a, na, fs_a, 1e6, "W1700K:", rx_a, 32) : -1;
	free(buf_a);
	printf("RELAY Stage 1 (Band %u on-DSP GFSK -> ARM demod): %s -> '%s'\n",
	       band_a, ok_a == 0 ? "DECODED" : "MISS", ok_a == 0 ? rx_a : "");
	if (ok_a != 0) return -1;

	/* Step 2: ARM modifies tag & forwards to Band B on-DSP GFSK TX, verify reception on Band B! */
	char fwd[33];
	memcpy(fwd, rx_a, 33);
	memcpy(fwd, "RELAY!:", 7);
	memcpy(words, fwd, 32);

	double fs_b = detect_rx_fs(io, band_b);
	uint32_t dtcm_b = MT7996_DSP_MCU_DTCM(band_b);
	adie_loopback_enable(io, band_b);
	tx_dfe_arm(io, band_b, 0x1u, 0x00000c00u, 0);
	fast_write_words(io, dtcm_b + DSP_TX_BUF_OFFSET, words, 8);
	w32(io, dtcm_b + 0x0cu, 0x8308fc08u);
	w32(io, dtcm_b + 0x10u, 0x00000c00u);
	w32(io, dtcm_b + 0x14u, 128u);
	w32(io, dtcm_b + 0x30u, 0);
	w32(io, dtcm_b + 0x34u, (uint32_t)-1024);
	w32(io, dtcm_b + 0x38u, 16384u);
	w32(io, dtcm_b + 0x3cu, 0);
	w32(io, dtcm_b + 0x40u, 600u);
	w32(io, dtcm_b + 0x44u, 0);
	w32(io, dtcm_b + 0x4cu, 5u);
	w32(io, dtcm_b + 0x50u, (uint32_t)llround((250e3 / 5e6) * 4294967296.0));
	w32(io, dtcm_b + 0x54u, 256u);
	w32(io, dtcm_b + 0x58u, 1u);
	w32(io, dtcm_b + 0x08u, DSP_CMD_MOD_GFSK);

	uint32_t *buf_b = NULL;
	int nb = rx_capture_buf(d, io, band_b, 16, &buf_b, NULL);
	w32(io, dtcm_b + 0x08u, DSP_CMD_IDLE);
	tx_dfe_disarm(io, band_b);
	adie_loopback_disable(io, band_b);

	char rx_b[33] = { 0 };
	int ok_b = (nb > 0 && buf_b) ? demod_gfsk_packet(buf_b, nb, fs_b, 1e6, "RELAY!:", rx_b, 32) : -1;
	free(buf_b);
	printf("RELAY Stage 2 (ARM forward -> Band %u on-DSP GFSK -> verify): %s -> '%s'\n",
	       band_b, ok_b == 0 ? "DECODED" : "MISS", ok_b == 0 ? rx_b : "");
	return ok_b;
}

/* =========================================================================
 * 6. SERVE: Standard SDR TX Network API (TCP/UDP IQ + JSON Control Plane)
 *    Compatible with GNU Radio TCP/UDP Sink (CF32/CS16/CS8), SoapySDR, Python
 * ========================================================================= */
struct srv_state {
	pthread_mutex_t lock;
	struct dev *d;
	const struct radio_io *io;
	const char *status_path;
	uint32_t band;
	int mode; /* TX_MODE_LOOPBACK | TX_MODE_DIGITAL | TX_MODE_ANTENNA */
	double freq_mhz;
	double rate_msps;
	double gain_db;
	int amp;
	int32_t i_bias, q_bias, iq_gain, iq_phase;
	int fmt; /* 0=cf32, 1=cs16, 2=cs8 */
	int armed;
	int streaming;
	int use_dma_tx; /* 1 when kernel W1700K_SDR_CAP_STREAM_TX + WM TXBR bridge active */
	uint32_t head;
	int allow_antenna;
	int tcp_iq;
	int udp_iq;
	atomic_int iq_stop;
};

static void srv_write_status(const char *path, const struct srv_state *s, const char *state_str);

static void srv_disarm(struct srv_state *s)
{
	if (!s->armed) return;
	uint32_t dtcm = MT7996_DSP_MCU_DTCM(s->band);
	if (s->use_dma_tx)
		w32(s->io, MT7996_PROBE_TXBR_CTRL, MT7996_PROBE_TXBR_CTRL_IDLE);
	w32(s->io, dtcm + 0x08u, DSP_CMD_IDLE);
	tx_dfe_disarm(s->io, s->band);
	if (s->mode == TX_MODE_ANTENNA) adie_tx_antenna_disable(s->io, s->band);
	else if (s->mode == TX_MODE_LOOPBACK) adie_loopback_disable(s->io, s->band);
	s->armed = 0;
	s->streaming = 0;
	srv_write_status(s->status_path, s, "ready");
}

static void srv_arm(struct srv_state *s)
{
	if (s->armed) return;
	dsp_boot_tx(s->io, s->band);
	if (s->mode == TX_MODE_ANTENNA) adie_tx_antenna_enable(s->io, s->band);
	else if (s->mode == TX_MODE_LOOPBACK) adie_loopback_enable(s->io, s->band);
	uint32_t idle = pack_sample(0, 0, s->i_bias, s->q_bias + 1024);
	tx_dfe_arm(s->io, s->band, 0x1u, idle, (int)llround(s->gain_db * 8.0));
	uint32_t dtcm = MT7996_DSP_MCU_DTCM(s->band);
	w32(s->io, dtcm + 0x0cu, 0x8308fc08u);
	w32(s->io, dtcm + 0x10u, idle);
	w32(s->io, dtcm + 0x30u, (uint32_t)s->i_bias);
	w32(s->io, dtcm + 0x34u, (uint32_t)s->q_bias);
	w32(s->io, dtcm + 0x38u, (uint32_t)s->iq_gain);
	w32(s->io, dtcm + 0x3cu, (uint32_t)s->iq_phase);
	w32(s->io, dtcm + 0x40u, (uint32_t)s->amp);
	s->armed = 1;
	srv_write_status(s->status_path, s, "active");
}

static int json_get_num(const char *s, const char *key, double *out)
{
	char pat[64];
	snprintf(pat, sizeof(pat), "\"%s\"", key);
	const char *p = strstr(s, pat);
	if (!p) return 0;
	p = strchr(p + strlen(pat), ':');
	if (!p) return 0;
	*out = strtod(p + 1, NULL);
	return 1;
}

static int json_get_str(const char *s, const char *key, char *out, size_t max)
{
	char pat[64];
	snprintf(pat, sizeof(pat), "\"%s\"", key);
	const char *p = strstr(s, pat);
	if (!p) return 0;
	p = strchr(p + strlen(pat), ':');
	if (!p) return 0;
	p = strchr(p, '"');
	if (!p) return 0;
	p++;
	const char *e = strchr(p, '"');
	if (!e) return 0;
	size_t n = (size_t)(e - p);
	if (n >= max) n = max - 1;
	memcpy(out, p, n); out[n] = '\0';
	return 1;
}

static void srv_handle_ctl(struct srv_state *s, const char *line, char *resp, size_t rmax)
{
	char cmd[32] = { 0 };
	if (!json_get_str(line, "cmd", cmd, sizeof(cmd))) {
		snprintf(resp, rmax, "{\"ok\":false,\"err\":\"missing cmd\"}\n");
		return;
	}
	uint32_t dtcm = MT7996_DSP_MCU_DTCM(s->band);
	if (!strcmp(cmd, "status")) {
		uint32_t sent = 0, und = 0, st = 0;
		if (s->armed) {
			r32(s->io, dtcm + 0x04u, &st);
			r32(s->io, dtcm + 0x28u, &und);
			r32(s->io, dtcm + 0x2cu, &sent);
		}
		snprintf(resp, rmax,
			 "{\"ok\":true,\"band\":%u,\"freq_mhz\":%.3f,\"rate_msps\":%.3f,\"gain_db\":%.2f,"
			 "\"format\":\"%s\",\"mode\":\"%s\",\"armed\":%d,\"dma_tx\":%d,\"state\":%u,\"samples_sent\":%u,\"underruns\":%u}\n",
			 s->band, s->freq_mhz, s->rate_msps, s->gain_db,
			 s->fmt == 0 ? "cf32" : s->fmt == 1 ? "cs16" : "cs8",
			 tx_mode_name(s->mode), s->armed, s->use_dma_tx, st, sent, und);
	} else if (!strcmp(cmd, "config")) {
		double v; char str[32];
		int need_rearm = 0, band_changed = 0;
		if (json_get_num(line, "band", &v)) {
			if (v < 0.0 || v > 2.0) {
				snprintf(resp, rmax, "{\"ok\":false,\"err\":\"band out of range [0..2]\"}\n");
				return;
			}
			uint32_t nb = (uint32_t)v;
			if (nb != s->band) {
				srv_disarm(s); s->band = nb; need_rearm = 1; band_changed = 1;
			}
		}
		if (json_get_num(line, "rate_msps", &v) && v >= 0.05 && v <= 17.78) s->rate_msps = v;
		if (json_get_num(line, "gain_db", &v)) {
			if (v < -16.0) v = -16.0;
			if (v > 15.875) v = 15.875;
			s->gain_db = v; need_rearm = 1;
		}
		if (json_get_num(line, "amp", &v)) {
			if (v < 0.0) v = 0.0;
			if (v > 1023.0) v = 1023.0;
			s->amp = (int)v;
		}
		if (json_get_str(line, "format", str, sizeof(str))) {
			if (!strcmp(str, "cf32")) s->fmt = 0;
			else if (!strcmp(str, "cs16")) s->fmt = 1;
			else if (!strcmp(str, "cs8")) s->fmt = 2;
		}
		if (json_get_str(line, "mode", str, sizeof(str))) {
			int nm = tx_mode_parse(str);
			if (nm == TX_MODE_ANTENNA && !s->allow_antenna) {
				snprintf(resp, rmax, "{\"ok\":false,\"err\":\"antenna mode requires --allow-antenna\"}\n");
				return;
			}
			if (nm != s->mode) { srv_disarm(s); s->mode = nm; need_rearm = 1; }
		}
		if (json_get_num(line, "freq_mhz", &v)) {
			double fmin = s->band == 0 ? 2000.0 : s->band == 1 ? 4600.0 : 5800.0;
			double fmax = s->band == 0 ? 2800.0 : s->band == 1 ? 6100.0 : 7600.0;
			if (v < fmin || v > fmax) {
				snprintf(resp, rmax, "{\"ok\":false,\"err\":\"freq_mhz out of band range\"}\n");
				return;
			}
			s->freq_mhz = v;
			struct radio_err err = { "" };
			uint64_t hz = (uint64_t)llround(v * 1e6);
			radio_rf(s->io, MT7996_PROBE_CTL_RF_TUNE, s->band, (uint32_t)hz, (uint32_t)(hz >> 32), NULL, &err);
		} else if (band_changed) {
			s->freq_mhz = s->band == 0 ? 2442.0 : s->band == 1 ? 5180.0 : 6105.0;
		}
		if (need_rearm && s->armed) { srv_disarm(s); srv_arm(s); }
		srv_write_status(s->status_path, s, s->armed ? "active" : "ready");
		snprintf(resp, rmax, "{\"ok\":true,\"band\":%u,\"freq_mhz\":%.3f,\"rate_msps\":%.3f,\"format\":\"%s\",\"mode\":\"%s\"}\n",
			 s->band, s->freq_mhz, s->rate_msps, s->fmt == 0 ? "cf32" : s->fmt == 1 ? "cs16" : "cs8",
			 tx_mode_name(s->mode));
	} else if (!strcmp(cmd, "tone")) {
		double f_khz = 1250.0, amp = s->amp;
		json_get_num(line, "freq_khz", &f_khz);
		json_get_num(line, "amp", &amp);
		if (amp < 0.0) amp = 0.0;
		if (amp > 1023.0) amp = 1023.0;
		srv_arm(s);
		dtcm = MT7996_DSP_MCU_DTCM(s->band);
		w32(s->io, dtcm + 0x14u, 128u); /* 5.000 Msps */
		w32(s->io, dtcm + 0x40u, (uint32_t)amp);
		w32(s->io, dtcm + 0x44u, (uint32_t)llround((f_khz * 1e3 / 5e6) * 4294967296.0));
		w32(s->io, dtcm + 0x08u, DSP_CMD_LIVE_NCO);
		snprintf(resp, rmax, "{\"ok\":true,\"cmd\":\"tone\",\"freq_khz\":%.2f,\"fs_msps\":5.0}\n", f_khz);
	} else if (!strcmp(cmd, "gfsk")) {
		char text[256] = "W1700K-SDR";
		double br = 1000.0, dev = 250.0, loop = 1.0;
		json_get_str(line, "text", text, sizeof(text));
		json_get_num(line, "bitrate_kbps", &br);
		json_get_num(line, "dev_khz", &dev);
		json_get_num(line, "loop", &loop);
		if (br < 1.0 || br > 2500.0) {
			snprintf(resp, rmax, "{\"ok\":false,\"err\":\"bitrate_kbps out of range [1..2500]\"}\n");
			return;
		}
		srv_arm(s);
		dtcm = MT7996_DSP_MCU_DTCM(s->band);
		size_t blen = strlen(text);
		uint32_t words[64] = { 0 };
		if (blen > 252) blen = 252;
		memcpy(words, text, blen);
		fast_write_words(s->io, dtcm + DSP_TX_BUF_OFFSET, words, (unsigned)((blen + 3) / 4));
		uint32_t sps = (uint32_t)llround(5000.0 / br);
		if (sps < 4) sps = 5;
		w32(s->io, dtcm + 0x14u, 128u);
		w32(s->io, dtcm + 0x44u, 0);
		w32(s->io, dtcm + 0x4cu, sps);
		w32(s->io, dtcm + 0x50u, (uint32_t)llround((dev * 1e3 / 5e6) * 4294967296.0));
		w32(s->io, dtcm + 0x54u, (uint32_t)(blen * 8));
		w32(s->io, dtcm + 0x58u, (uint32_t)(loop != 0.0));
		w32(s->io, dtcm + 0x08u, DSP_CMD_MOD_GFSK);
		snprintf(resp, rmax, "{\"ok\":true,\"cmd\":\"gfsk\",\"bytes\":%zu,\"bitrate_kbps\":%.1f}\n", blen, br);
	} else if (!strcmp(cmd, "lora")) {
		double sf = 7, bw = 500, pre = 8, sw = 0x12, loop = 1;
		json_get_num(line, "sf", &sf);
		json_get_num(line, "bw_khz", &bw);
		json_get_num(line, "preamble", &pre);
		json_get_num(line, "sync_word", &sw);
		json_get_num(line, "loop", &loop);
		if (sf < 5.0 || sf > 12.0 || bw < 10.0 || bw > 2500.0) {
			snprintf(resp, rmax, "{\"ok\":false,\"err\":\"lora sf [5..12] or bw_khz [10..2500] invalid\"}\n");
			return;
		}
		srv_arm(s);
		dtcm = MT7996_DSP_MCU_DTCM(s->band);
		uint16_t syms[16] = { 10, 25, 42, 63, 88, 105, 17, 99, 5, 120, 33, 77, 12, 54, 91, 2 };
		uint32_t words[8];
		memcpy(words, syms, sizeof(syms));
		fast_write_words(s->io, dtcm + DSP_TX_BUF_OFFSET, words, 8);
		uint32_t osr = (uint32_t)llround(5000.0 / bw);
		if (osr < 4) osr = 10;
		w32(s->io, dtcm + 0x14u, 128u); /* 5.000 Msps */
		w32(s->io, dtcm + 0x18u, 16u);
		w32(s->io, dtcm + 0x44u, 0);
		w32(s->io, dtcm + 0x4cu, (uint32_t)sf);
		w32(s->io, dtcm + 0x50u, osr);
		w32(s->io, dtcm + 0x54u, ((uint32_t)(loop != 0.0) << 16) | ((uint32_t)pre & 0xffffu));
		w32(s->io, dtcm + 0x58u, (uint32_t)sw);
		w32(s->io, dtcm + 0x08u, DSP_CMD_MOD_LORA);
		snprintf(resp, rmax, "{\"ok\":true,\"cmd\":\"lora\",\"sf\":%d,\"bw_khz\":%.1f,\"osr\":%u}\n", (int)sf, bw, osr);
	} else if (!strcmp(cmd, "rx_cap")) {
		double rb = s->band, sl = 16, tf = 1500.0;
		json_get_num(line, "band", &rb);
		json_get_num(line, "slices", &sl);
		json_get_num(line, "probe_khz", &tf);
		if (rb < 0.0 || rb > 2.0 || sl < 1.0 || sl > 256.0) {
			snprintf(resp, rmax, "{\"ok\":false,\"err\":\"rx_cap band [0..2] or slices [1..256] invalid\"}\n");
			return;
		}
		uint32_t *buf = NULL;
		double fs_rx = detect_rx_fs(s->io, (uint32_t)rb);
		int n = rx_capture_buf(s->d, s->io, (uint32_t)rb, (unsigned)sl, &buf, NULL);
		if (n >= 4096 && buf) {
			double sig = 0, img = 0, dc = 0;
			dft_tone(buf, n, fs_rx, +tf * 1e3, &sig, NULL);
			dft_tone(buf, n, fs_rx, -tf * 1e3, &img, NULL);
			dft_tone(buf, n, fs_rx, 0.0,       &dc,  NULL);
			snprintf(resp, rmax,
				 "{\"ok\":true,\"band\":%u,\"samples\":%d,\"fs_rx_msps\":%.1f,"
				 "\"probe_khz\":%.1f,\"sig_db\":%.2f,\"imrr_db\":%.2f,\"lo_dbc\":%.2f}\n",
				 (uint32_t)rb, n, fs_rx / 1e6, tf, sig, sig - img, dc - sig);
		} else {
			snprintf(resp, rmax, "{\"ok\":false,\"err\":\"rx capture failed\"}\n");
		}
		free(buf);
	} else if (!strcmp(cmd, "stop")) {
		srv_disarm(s);
		snprintf(resp, rmax, "{\"ok\":true,\"cmd\":\"stop\"}\n");
	} else {
		snprintf(resp, rmax, "{\"ok\":false,\"err\":\"unknown cmd\"}\n");
	}
}

static void srv_ring_push(struct srv_state *s, uint32_t dtcm, const uint32_t *words, unsigned nw)
{
	if (!nw) return;
	if (s->use_dma_tx) {
		if (dev_stream_tx_send(s->d, words, (size_t)nw * 4u, 2000u) == 0) {
			s->head += nw;
			return;
		}
		/* Fall back cleanly to CTL+MEM_DMA if DMA TX reports an error */
		w32(s->io, MT7996_PROBE_TXBR_CTRL, MT7996_PROBE_TXBR_CTRL_IDLE);
		s->use_dma_tx = 0;
	}
	fast_ring_push(s->io, dtcm, words, nw, &s->head);
}

/* Convert incoming network IQ bytes (CF32 / CS16 / CS8) into DSP words and push to DTCM ring */
static void srv_push_iq_bytes(struct srv_state *s, const uint8_t *raw, size_t len)
{
	if (len < 4) return;
	pthread_mutex_lock(&s->lock);
	if (!s->armed) srv_arm(s);
	uint32_t dtcm = MT7996_DSP_MCU_DTCM(s->band);
	if (!s->streaming) {
		uint32_t period = (uint32_t)llround(640.0 / s->rate_msps);
		if (period < 40u) period = 40u;
		w32(s->io, dtcm + 0x14u, period);
		w32(s->io, dtcm + 0x1cu, RING_MASK);
		w32(s->io, dtcm + 0x20u, 0);
		w32(s->io, dtcm + 0x24u, 0);
		w32(s->io, dtcm + 0x28u, 0);
		s->head = 0;
		if (s->use_dma_tx) {
			w32(s->io, MT7996_PROBE_TXBR_RING_BASE, dtcm + DSP_TX_BUF_OFFSET);
			w32(s->io, MT7996_PROBE_TXBR_RING_MASK, RING_MASK);
			w32(s->io, MT7996_PROBE_TXBR_HEAD_ADDR, dtcm + 0x20u);
			w32(s->io, MT7996_PROBE_TXBR_TAIL_ADDR, dtcm + 0x24u);
			w32(s->io, MT7996_PROBE_TXBR_CTRL, MT7996_PROBE_TXBR_CTRL_BRIDGE);
		}
		w32(s->io, dtcm + 0x08u, (s->fmt == 2) ? DSP_CMD_PLAY_RING_I8 : DSP_CMD_PLAY_RING);
		s->streaming = 1;
	}
	uint32_t words[WM_HELPER_MAX_WORDS];
	unsigned nw = 0;
	if (s->fmt == 0) { /* CF32: 8 bytes/sample */
		size_t ns = len / 8u;
		const float *fp = (const float *)raw;
		for (size_t i = 0; i < ns; i++) {
			words[nw++] = pack_sample((int32_t)llround(fp[2*i] * s->amp),
						  (int32_t)llround(fp[2*i+1] * s->amp),
						  s->i_bias, s->q_bias + 1024);
			if (nw == WM_HELPER_MAX_WORDS) {
				srv_ring_push(s, dtcm, words, nw);
				nw = 0;
			}
		}
	} else if (s->fmt == 1) { /* CS16: 4 bytes/sample */
		size_t ns = len / 4u;
		const int16_t *sp = (const int16_t *)raw;
		double sc = (double)s->amp / 32767.0;
		for (size_t i = 0; i < ns; i++) {
			words[nw++] = pack_sample((int32_t)llround(sp[2*i] * sc),
						  (int32_t)llround(sp[2*i+1] * sc),
						  s->i_bias, s->q_bias + 1024);
			if (nw == WM_HELPER_MAX_WORDS) {
				srv_ring_push(s, dtcm, words, nw);
				nw = 0;
			}
		}
	} else { /* CS8: 2 bytes/sample -> 2 samples per u32 word (PLAY_RING_I8!) */
		size_t nwords = len / 4u;
		const uint32_t *wp = (const uint32_t *)raw;
		for (size_t i = 0; i < nwords; i++) {
			words[nw++] = wp[i];
			if (nw == WM_HELPER_MAX_WORDS) {
				srv_ring_push(s, dtcm, words, nw);
				nw = 0;
			}
		}
	}
	if (nw > 0) srv_ring_push(s, dtcm, words, nw);
	pthread_mutex_unlock(&s->lock);
}

static int make_listen_sock(const char *listen_ip, int port, int is_udp)
{
	int fd = socket(AF_INET, is_udp ? SOCK_DGRAM : SOCK_STREAM, 0);
	if (fd < 0) return -1;
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in sa = {
		.sin_family = AF_INET,
		.sin_addr.s_addr = htonl(INADDR_ANY),
		.sin_port = htons((uint16_t)port),
	};
	if (listen_ip && *listen_ip && strcmp(listen_ip, "0.0.0.0") != 0) {
		if (inet_pton(AF_INET, listen_ip, &sa.sin_addr) != 1) {
			close(fd);
			return -1;
		}
	}
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) { close(fd); return -1; }
	if (!is_udp && listen(fd, 4) < 0) { close(fd); return -1; }
	return fd;
}

static void srv_send_all(int fd, const char *buf, size_t len)
{
	size_t off = 0;
	while (off < len) {
		ssize_t w = send(fd, buf + off, len - off, MSG_NOSIGNAL);
		if (w <= 0) {
			if (w < 0 && errno == EINTR) continue;
			break;
		}
		off += (size_t)w;
	}
}

static void srv_write_status(const char *path, const struct srv_state *s, const char *state_str)
{
	if (!path || !*path) return;
	char tmp[256];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f) return;
	fprintf(f, "{\"state\":\"%s\",\"band\":%u,\"freq_mhz\":%.3f,\"rate_msps\":%.3f,"
		   "\"mode\":\"%s\",\"armed\":%d,\"dma_tx\":%d}\n",
		state_str, s->band, s->freq_mhz, s->rate_msps,
		tx_mode_name(s->mode), s->armed, s->use_dma_tx);
	fclose(f);
	rename(tmp, path);
}

/* Dedicated TX IQ feeder thread: services TCP/UDP :7701 continuously without blocking :7702 JSON/RX. */
static void *srv_iq_thread(void *arg)
{
	struct srv_state *st = (struct srv_state *)arg;
	int iq_cli = -1;
	uint8_t rxbuf[8192 + 8];
	size_t carry_len = 0;

	while (!g_stop && !atomic_load(&st->iq_stop)) {
		struct pollfd pfds[3] = {
			{ .fd = st->tcp_iq, .events = POLLIN },
			{ .fd = st->udp_iq, .events = POLLIN },
			{ .fd = iq_cli,     .events = POLLIN },
		};
		int r = poll(pfds, 3, 100);
		if (r <= 0) continue;

		if (pfds[0].revents & POLLIN) {
			int c = accept(st->tcp_iq, NULL, NULL);
			if (c >= 0) {
				if (iq_cli >= 0) close(iq_cli);
				iq_cli = c;
				carry_len = 0;
				int one = 1;
				setsockopt(iq_cli, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
			}
		}
		if (pfds[1].revents & POLLIN) {
			uint8_t ubuf[8192];
			ssize_t n = recv(st->udp_iq, ubuf, sizeof(ubuf), 0);
			if (n > 0) srv_push_iq_bytes(st, ubuf, (size_t)n);
		}
		if (iq_cli >= 0 && (pfds[2].revents & (POLLIN | POLLHUP | POLLERR))) {
			ssize_t n = recv(iq_cli, rxbuf + carry_len, 8192, 0);
			if (n <= 0) {
				close(iq_cli);
				iq_cli = -1;
				carry_len = 0;
				pthread_mutex_lock(&st->lock);
				srv_disarm(st);
				pthread_mutex_unlock(&st->lock);
			} else {
				size_t total = carry_len + (size_t)n;
				pthread_mutex_lock(&st->lock);
				size_t align = (st->fmt == 0) ? 8u : 4u;
				pthread_mutex_unlock(&st->lock);
				size_t send_len = (total / align) * align;
				if (send_len > 0)
					srv_push_iq_bytes(st, rxbuf, send_len);
				carry_len = total - send_len;
				if (carry_len > 0)
					memmove(rxbuf, rxbuf + send_len, carry_len);
			}
		}
	}
	if (iq_cli >= 0) close(iq_cli);
	return NULL;
}

static int cmd_serve(struct dev *d, const struct radio_io *io, const char *listen_ip, int iq_port, int ctl_port,
		     uint32_t band, int mode, int allow_antenna, const char *status_path)
{
	if (band > 2) return -1;
	if (mode == TX_MODE_ANTENNA && !allow_antenna) {
		fprintf(stderr, "w1700k-txd: antenna mode requires --allow-antenna\n");
		return -1;
	}
	if (ensure_radio_up(d, io, 0)) return -1;
	if (wm_unlock_guarded(io, allow_antenna) || stage_wm_helper(io) || dsp_boot_tx(io, band))
		return -1;

	uint32_t txbr_magic = 0;
	r32(io, MT7996_PROBE_TXBR_MAGIC, &txbr_magic);
	int use_dma_tx = (dev_has_stream_tx(d) && txbr_magic == MT7996_PROBE_TXBR_MAGIC_VAL) ? 1 : 0;

	int tcp_iq = make_listen_sock(listen_ip, iq_port, 0);
	int udp_iq = make_listen_sock(listen_ip, iq_port, 1);
	int tcp_ctl = make_listen_sock(listen_ip, ctl_port, 0);
	if (tcp_iq < 0 || udp_iq < 0 || tcp_ctl < 0) {
		perror("socket/bind");
		if (tcp_iq >= 0) close(tcp_iq);
		if (udp_iq >= 0) close(udp_iq);
		if (tcp_ctl >= 0) close(tcp_ctl);
		return -1;
	}

	struct srv_state st = {
		.d = d, .io = io, .status_path = status_path, .band = band, .mode = mode,
		.freq_mhz = band == 0 ? 2442.0 : band == 1 ? 5180.0 : 6105.0,
		.rate_msps = 0.25, .gain_db = 0.0, .amp = 650,
		.i_bias = 0, .q_bias = -1024, .iq_gain = 16384, .iq_phase = 0,
		.fmt = 0, .use_dma_tx = use_dma_tx, .allow_antenna = allow_antenna,
		.tcp_iq = tcp_iq, .udp_iq = udp_iq,
	};
	atomic_init(&st.iq_stop, 0);
	pthread_mutex_init(&st.lock, NULL);
	srv_write_status(status_path, &st, "ready");
	printf("w1700k-txd serve listening (2-thread) on %s: IQ TCP/UDP :%d (CF32/CS16/CS8), Control TCP :%d (JSON), "
	       "band=%u mode=%s allow_antenna=%d path=%s\n",
	       listen_ip && *listen_ip ? listen_ip : "0.0.0.0",
	       iq_port, ctl_port, band, tx_mode_name(mode), allow_antenna,
	       use_dma_tx ? "WFDMA0-TX17+MEM_DMA" : "CTL+MEM_DMA");
	fflush(stdout);

	pthread_t iq_tid;
	int have_iq_tid = (pthread_create(&iq_tid, NULL, srv_iq_thread, &st) == 0);

	int ctl_cli = -1;
	char linebuf[2048];
	size_t line_len = 0;

	/* Main thread: dedicated JSON control & full-duplex RX capture loop on :7702 */
	while (!g_stop) {
		struct pollfd pfds[2] = {
			{ .fd = tcp_ctl, .events = POLLIN },
			{ .fd = ctl_cli, .events = POLLIN },
		};
		int r = poll(pfds, 2, 200);
		if (r <= 0) continue;

		if (pfds[0].revents & POLLIN) {
			int c = accept(tcp_ctl, NULL, NULL);
			if (c >= 0) {
				if (ctl_cli >= 0) close(ctl_cli);
				ctl_cli = c;
				line_len = 0;
				int one = 1;
				setsockopt(ctl_cli, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
			}
		}
		if (ctl_cli >= 0 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
			if (line_len >= sizeof(linebuf) - 1) {
				close(ctl_cli);
				ctl_cli = -1;
				line_len = 0;
				continue;
			}
			ssize_t n = recv(ctl_cli, linebuf + line_len, sizeof(linebuf) - 1 - line_len, 0);
			if (n <= 0) {
				close(ctl_cli);
				ctl_cli = -1;
				line_len = 0;
			} else {
				line_len += (size_t)n;
				linebuf[line_len] = '\0';
				char *start = linebuf;
				char *nl;
				while ((nl = strchr(start, '\n')) != NULL) {
					*nl = '\0';
					if (*start && strchr(start, '{')) {
						char resp[512];
						pthread_mutex_lock(&st.lock);
						srv_handle_ctl(&st, start, resp, sizeof(resp));
						pthread_mutex_unlock(&st.lock);
						srv_send_all(ctl_cli, resp, strlen(resp));
					}
					start = nl + 1;
				}
				size_t rem = (size_t)(linebuf + line_len - start);
				if (rem > 0 && start != linebuf)
					memmove(linebuf, start, rem);
				line_len = rem;
			}
		}
	}

	atomic_store(&st.iq_stop, 1);
	if (have_iq_tid) pthread_join(iq_tid, NULL);
	pthread_mutex_lock(&st.lock);
	srv_disarm(&st);
	srv_write_status(status_path, &st, "stopped");
	pthread_mutex_unlock(&st.lock);
	pthread_mutex_destroy(&st.lock);
	if (ctl_cli >= 0) close(ctl_cli);
	close(tcp_iq); close(udp_iq); close(tcp_ctl);
	return 0;
}

#endif
