/* SPDX-License-Identifier: MIT
 * w1700k-tx v2: Full-duplex 3-band arbitrary-IQ SDR & ARM+DSP RF toolkit for Gemtek W1700K.
 * Safe by default: loopback (ePA strictly OFF) or digital (0 mW). Zero persistent flash writes.
 */
#include "radio_tx_hal.h"
#include "tx_tools.h"

static uint32_t *gen_tone(double fs, double f1_hz, double f2_hz, unsigned n, int amp, int it, int qt)
{
	uint32_t *buf = malloc(n * sizeof(uint32_t));
	double scale = (f2_hz != 0.0) ? (amp * 0.5) : (double)amp;
	for (unsigned i = 0; i < n; i++) {
		double t = (double)i / fs;
		double re = scale * cos(2.0 * M_PI * f1_hz * t);
		double im = scale * sin(2.0 * M_PI * f1_hz * t);
		if (f2_hz != 0.0) {
			re += scale * cos(2.0 * M_PI * f2_hz * t);
			im += scale * sin(2.0 * M_PI * f2_hz * t);
		}
		buf[i] = pack_sample((int32_t)llround(re), (int32_t)llround(im), it, qt);
	}
	return buf;
}

static uint32_t *gen_chirp(double fs, double f0_hz, double f1_hz, unsigned n, int amp, int it, int qt)
{
	uint32_t *buf = malloc(n * sizeof(uint32_t));
	double T = (double)n / fs;
	for (unsigned i = 0; i < n; i++) {
		double t = (double)i / fs;
		double ph = 2.0 * M_PI * (f0_hz * t + 0.5 * (f1_hz - f0_hz) * t * t / T);
		buf[i] = pack_sample((int32_t)llround(amp * cos(ph)), (int32_t)llround(amp * sin(ph)), it, qt);
	}
	return buf;
}

static uint32_t *load_iq_file(const char *path, int fmt, unsigned *out_n, int amp, int it, int qt)
{
	FILE *f = fopen(path, "rb");
	if (!f) { perror(path); return NULL; }
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	if (sz <= 0) { fclose(f); return NULL; }
	fseek(f, 0, SEEK_SET);
	if (fmt == 2) { /* cs8: packed 2 samples per u32 word */
		unsigned nw = (unsigned)(sz / 4);
		if (nw == 0) { fclose(f); return NULL; }
		uint32_t *buf = malloc((size_t)nw * 4u);
		if (!buf || fread(buf, 4, nw, f) != nw) { free(buf); fclose(f); return NULL; }
		fclose(f);
		*out_n = nw;
		return buf;
	}
	size_t step = (fmt == 0) ? 8u : 4u;
	unsigned n = (unsigned)(sz / (long)step);
	if (n == 0) { fclose(f); return NULL; }
	uint32_t *buf = malloc((size_t)n * sizeof(uint32_t));
	if (!buf) { fclose(f); return NULL; }
	if (fmt == 0) {
		float *tmp = malloc((size_t)n * 8u);
		if (!tmp || fread(tmp, 8, n, f) != n) { free(tmp); free(buf); fclose(f); return NULL; }
		for (unsigned i = 0; i < n; i++)
			buf[i] = pack_sample((int32_t)llround(tmp[2*i] * amp), (int32_t)llround(tmp[2*i+1] * amp), it, qt);
		free(tmp);
	} else {
		int16_t *tmp = malloc((size_t)n * 4u);
		if (!tmp || fread(tmp, 4, n, f) != n) { free(tmp); free(buf); fclose(f); return NULL; }
		double s = (double)amp / 32767.0;
		for (unsigned i = 0; i < n; i++)
			buf[i] = pack_sample((int32_t)llround(tmp[2*i] * s), (int32_t)llround(tmp[2*i+1] * s), it, qt);
		free(tmp);
	}
	fclose(f);
	*out_n = n;
	return buf;
}

static void usage(void)
{
	fprintf(stderr,
		"w1700k-txd — Full-duplex 3-band arbitrary-IQ SDR & ARM+DSP RF toolkit\n"
		"Usage:\n"
		"  w1700k-txd bringup [0|1|2]\n"
		"  w1700k-txd stop\n"
		"  w1700k-txd bench [-b 0|1|2]\n"
		"  w1700k-txd autocal [-b 0|1|2] [-f MHz]\n"
		"  w1700k-txd vna [-b 0|1|2] [--f0 kHz] [--f1 kHz] [--steps N]\n"
		"  w1700k-txd radar [-b 0|1|2] [--bw kHz] [--len N]\n"
		"  w1700k-txd relay [--band-a 0] [--band-b 2] [--text MSG]\n"
		"  w1700k-txd serve [--listen IP] [--port 7701] [--ctl-port 7702] [-b 0|1|2] [-m loopback|digital|antenna] [--allow-antenna] [--status PATH]\n"
		"  w1700k-txd tx [-b 0|1|2] [-f MHz] [-r Msps] [-g dB] [-a 0..1023] [-m loopback|digital|antenna]\n"
		"                [--i-trim N] [--q-trim N] [--iq-gain Q14] [--iq-phase Q14]\n"
		"                (--tone kHz | --twotone f1,f2 | --chirp f0,f1[,N]\n"
		"                 | --mod-nco kHz | --mod-gfsk TEXT [--bitrate k] [--dev k] [--if k]\n"
		"                 | --mod-lora SF,BW_kHz[,PRE,SW] [--if k] | --mod-fmcw f0,f1,len[,tri]\n"
		"                 | --cf32 FILE | --ci16 FILE | --cs8 FILE)\n"
		"                [--once] [-d sec] [--rx out.bin [--rx-band B] [--slices N]]\n");
}

int main(int argc, char **argv)
{
	if (argc < 2) { usage(); return 2; }
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	struct sigaction sa_usr1 = { .sa_handler = on_usr1 };
	sigaction(SIGUSR1, &sa_usr1, NULL);

	struct dev d = { .fd = open("/dev/w1700k-sdr", O_RDWR | O_CLOEXEC) };
	if (d.fd < 0) { perror("/dev/w1700k-sdr"); return 1; }
	const struct radio_io io = { .ctl = dev_ctl, .nap = dev_nap, .ctx = &d };

	const char *sub = argv[1];
	int rc = 0;

	if (!strcmp(sub, "bringup")) {
		uint32_t bw = argc >= 3 ? (uint32_t)strtoul(argv[2], NULL, 0) : 0;
		rc = do_bringup(&d, &io, bw);
	} else if (!strcmp(sub, "stop")) {
		wm_unlock(&io);
		for (uint32_t b = 0; b < 3; b++) {
			uint32_t dtcm = MT7996_DSP_MCU_DTCM(b), magic = 0;
			if (!r32(&io, dtcm, &magic) && magic == DSP_TX_MAGIC)
				w32(&io, dtcm + 0x08u, DSP_CMD_IDLE);
			tx_dfe_disarm(&io, b);
			adie_tx_antenna_disable(&io, b);
		}
		printf("all 3 bands disarmed and silent\n");
	} else if (!strcmp(sub, "bench")) {
		uint32_t band = 0;
		for (int i = 2; i + 1 < argc; i++)
			if (!strcmp(argv[i], "-b") || !strcmp(argv[i], "--band")) band = (uint32_t)strtoul(argv[++i], NULL, 0);
		rc = ensure_radio_up(&d, &io, 0) ? -1 : cmd_bench(&io, band);
	} else if (!strcmp(sub, "autocal")) {
		uint32_t band = 0; double freq = 0.0;
		for (int i = 2; i + 1 < argc; i++) {
			if (!strcmp(argv[i], "-b") || !strcmp(argv[i], "--band")) band = (uint32_t)strtoul(argv[++i], NULL, 0);
			else if (!strcmp(argv[i], "-f") || !strcmp(argv[i], "--freq")) freq = strtod(argv[++i], NULL);
		}
		rc = ensure_radio_up(&d, &io, 0) ? -1 : cmd_autocal(&d, &io, band, freq);
	} else if (!strcmp(sub, "vna")) {
		uint32_t band = 0; double f0 = -7500.0, f1 = 7500.0; int steps = 15;
		for (int i = 2; i + 1 < argc; i++) {
			if (!strcmp(argv[i], "-b") || !strcmp(argv[i], "--band")) band = (uint32_t)strtoul(argv[++i], NULL, 0);
			else if (!strcmp(argv[i], "--f0")) f0 = strtod(argv[++i], NULL);
			else if (!strcmp(argv[i], "--f1")) f1 = strtod(argv[++i], NULL);
			else if (!strcmp(argv[i], "--steps")) steps = atoi(argv[++i]);
		}
		rc = ensure_radio_up(&d, &io, 0) ? -1 : cmd_vna(&d, &io, band, f0, f1, steps);
	} else if (!strcmp(sub, "radar")) {
		uint32_t band = 0; double bw = 4400.0; unsigned len = 1024;
		for (int i = 2; i + 1 < argc; i++) {
			if (!strcmp(argv[i], "-b") || !strcmp(argv[i], "--band")) band = (uint32_t)strtoul(argv[++i], NULL, 0);
			else if (!strcmp(argv[i], "--bw")) bw = strtod(argv[++i], NULL);
			else if (!strcmp(argv[i], "--len")) len = (unsigned)strtoul(argv[++i], NULL, 0);
		}
		rc = ensure_radio_up(&d, &io, 0) ? -1 : cmd_radar(&d, &io, band, bw, len);
	} else if (!strcmp(sub, "relay")) {
		uint32_t ba = 0, bb = 2; const char *msg = "CROSSBAND-ARM-DSP-OK!";
		for (int i = 2; i + 1 < argc; i++) {
			if (!strcmp(argv[i], "--band-a")) ba = (uint32_t)strtoul(argv[++i], NULL, 0);
			else if (!strcmp(argv[i], "--band-b")) bb = (uint32_t)strtoul(argv[++i], NULL, 0);
			else if (!strcmp(argv[i], "--text")) msg = argv[++i];
		}
		rc = ensure_radio_up(&d, &io, 0) ? -1 : cmd_relay(&d, &io, ba, bb, msg);
	} else if (!strcmp(sub, "serve")) {
		const char *listen_ip = "127.0.0.1";
		int port = 7701, cport = 7702, mode = TX_MODE_LOOPBACK, allow_ant = 0;
		uint32_t band = 0; const char *st_path = NULL;
		for (int i = 2; i < argc; i++) {
			if (!strcmp(argv[i], "--listen") && i + 1 < argc) listen_ip = argv[++i];
			else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--ctl-port") && i + 1 < argc) cport = atoi(argv[++i]);
			else if ((!strcmp(argv[i], "-b") || !strcmp(argv[i], "--band")) && i + 1 < argc) band = (uint32_t)strtoul(argv[++i], NULL, 0);
			else if ((!strcmp(argv[i], "-m") || !strcmp(argv[i], "--mode")) && i + 1 < argc) mode = tx_mode_parse(argv[++i]);
			else if (!strcmp(argv[i], "--allow-antenna")) allow_ant = 1;
			else if (!strcmp(argv[i], "--status") && i + 1 < argc) st_path = argv[++i];
		}
		if (mode == TX_MODE_ANTENNA) allow_ant = 1;
		rc = cmd_serve(&d, &io, listen_ip, port, cport, band, mode, allow_ant, st_path);
	} else if (!strcmp(sub, "tx")) {
		uint32_t band = 0, rx_band = 99, rx_slices = 32;
		double freq_mhz = 0.0, rate_msps = 16.0, gain_db = 0.0, duration = 0.5;
		int amp = 650, i_trim = 0, q_trim = 0, iq_gain = 16384, iq_phase = 0, oneshot = 0, mode = TX_MODE_LOOPBACK;
		const char *rx_out = NULL, *cf32_path = NULL, *ci16_path = NULL, *cs8_path = NULL;
		const char *mod_gfsk = NULL;
		int has_tone = 0, has_twotone = 0, has_chirp = 0, has_nco = 0, has_lora = 0, has_fmcw = 0;
		double tone1_khz = 1500.0, tone2_khz = 0.0, chirp_f0 = -4000.0, chirp_f1 = 4000.0;
		double gfsk_br = 1000.0, gfsk_dev = 250.0, mod_if_khz = 0.0;
		int lora_sf = 7, lora_pre = 8, lora_sw = 0x12, fmcw_tri = 0;
		double lora_bw = 500.0;
		unsigned wf_n = 4096;

		for (int i = 2; i < argc; i++) {
			if ((!strcmp(argv[i], "-b") || !strcmp(argv[i], "--band")) && i + 1 < argc) band = (uint32_t)strtoul(argv[++i], NULL, 0);
			else if ((!strcmp(argv[i], "-f") || !strcmp(argv[i], "--freq")) && i + 1 < argc) freq_mhz = strtod(argv[++i], NULL);
			else if ((!strcmp(argv[i], "-r") || !strcmp(argv[i], "--rate")) && i + 1 < argc) rate_msps = strtod(argv[++i], NULL);
			else if ((!strcmp(argv[i], "-g") || !strcmp(argv[i], "--gain")) && i + 1 < argc) gain_db = strtod(argv[++i], NULL);
			else if ((!strcmp(argv[i], "-a") || !strcmp(argv[i], "--amp")) && i + 1 < argc) amp = atoi(argv[++i]);
			else if ((!strcmp(argv[i], "-d") || !strcmp(argv[i], "--duration")) && i + 1 < argc) duration = strtod(argv[++i], NULL);
			else if (!strcmp(argv[i], "--i-trim") && i + 1 < argc) i_trim = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--q-trim") && i + 1 < argc) q_trim = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--iq-gain") && i + 1 < argc) iq_gain = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--iq-phase") && i + 1 < argc) iq_phase = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--once")) oneshot = 1;
			else if ((!strcmp(argv[i], "-m") || !strcmp(argv[i], "--mode")) && i + 1 < argc) mode = tx_mode_parse(argv[++i]);
			else if (!strcmp(argv[i], "--tone") && i + 1 < argc) { has_tone = 1; tone1_khz = strtod(argv[++i], NULL); }
			else if (!strcmp(argv[i], "--twotone") && i + 1 < argc) { has_twotone = 1; sscanf(argv[++i], "%lf,%lf", &tone1_khz, &tone2_khz); }
			else if (!strcmp(argv[i], "--chirp") && i + 1 < argc) { has_chirp = 1; sscanf(argv[++i], "%lf,%lf,%u", &chirp_f0, &chirp_f1, &wf_n); }
			else if (!strcmp(argv[i], "--mod-nco") && i + 1 < argc) { has_nco = 1; tone1_khz = strtod(argv[++i], NULL); }
			else if (!strcmp(argv[i], "--mod-gfsk") && i + 1 < argc) { mod_gfsk = argv[++i]; }
			else if (!strcmp(argv[i], "--bitrate") && i + 1 < argc) { gfsk_br = strtod(argv[++i], NULL); }
			else if (!strcmp(argv[i], "--dev") && i + 1 < argc) { gfsk_dev = strtod(argv[++i], NULL); }
			else if (!strcmp(argv[i], "--if") && i + 1 < argc) { mod_if_khz = strtod(argv[++i], NULL); }
			else if (!strcmp(argv[i], "--mod-lora") && i + 1 < argc) {
				has_lora = 1;
				sscanf(argv[++i], "%d,%lf,%d,%i", &lora_sf, &lora_bw, &lora_pre, &lora_sw);
			} else if (!strcmp(argv[i], "--mod-fmcw") && i + 1 < argc) {
				has_fmcw = 1;
				sscanf(argv[++i], "%lf,%lf,%u,%d", &chirp_f0, &chirp_f1, &wf_n, &fmcw_tri);
			} else if (!strcmp(argv[i], "--cf32") && i + 1 < argc) cf32_path = argv[++i];
			else if (!strcmp(argv[i], "--ci16") && i + 1 < argc) ci16_path = argv[++i];
			else if (!strcmp(argv[i], "--cs8") && i + 1 < argc) cs8_path = argv[++i];
			else if (!strcmp(argv[i], "--rx") && i + 1 < argc) rx_out = argv[++i];
			else if (!strcmp(argv[i], "--rx-band") && i + 1 < argc) rx_band = (uint32_t)strtoul(argv[++i], NULL, 0);
			else if (!strcmp(argv[i], "--slices") && i + 1 < argc) rx_slices = (uint32_t)strtoul(argv[++i], NULL, 0);
		}
		if (rx_band == 99) rx_band = band;
		if (ensure_radio_up(&d, &io, 0) || wm_unlock(&io) || stage_wm_helper(&io) || dsp_boot_tx(&io, band)) { close(d.fd); return 1; }
		if (freq_mhz > 0.0) {
			struct radio_err err = { "" };
			uint64_t hz = (uint64_t)llround(freq_mhz * 1e6);
			radio_rf(&io, MT7996_PROBE_CTL_RF_TUNE, band, (uint32_t)hz, (uint32_t)(hz >> 32), NULL, &err);
		}

		uint32_t dtcm = MT7996_DSP_MCU_DTCM(band);
		uint32_t idle_word = pack_sample(0, 0, i_trim, q_trim);
		if (mode == TX_MODE_ANTENNA) adie_tx_antenna_enable(&io, band);
		else if (mode == TX_MODE_LOOPBACK) adie_loopback_enable(&io, band);
		tx_dfe_arm(&io, band, 0x1u, idle_word, (int)llround(gain_db * 8.0));

		w32(&io, dtcm + 0x0cu, 0x8308fc08u);
		w32(&io, dtcm + 0x10u, idle_word);
		w32(&io, dtcm + 0x30u, (uint32_t)i_trim);
		w32(&io, dtcm + 0x34u, (uint32_t)(-1024 + q_trim));
		w32(&io, dtcm + 0x38u, (uint32_t)iq_gain);
		w32(&io, dtcm + 0x3cu, (uint32_t)iq_phase);
		w32(&io, dtcm + 0x40u, (uint32_t)amp);

		if (has_nco || mod_gfsk || has_lora || has_fmcw) {
			double fs_mod = 5.0e6;
			uint32_t period = 128u;
			w32(&io, dtcm + 0x14u, period);
			w32(&io, dtcm + 0x44u, (uint32_t)llround((mod_if_khz * 1e3 / fs_mod) * 4294967296.0));
			if (has_nco) {
				w32(&io, dtcm + 0x44u, (uint32_t)llround((tone1_khz * 1e3 / fs_mod) * 4294967296.0));
				w32(&io, dtcm + 0x08u, DSP_CMD_LIVE_NCO);
				printf("DSP%u LIVE_NCO: %.1f kHz @ 5.0 Msps (mode=%s)\n", band, tone1_khz, tx_mode_name(mode));
			} else if (mod_gfsk) {
				size_t blen = strlen(mod_gfsk);
				uint32_t words[256] = { 0 };
				if (blen > 1020) blen = 1020;
				memcpy(words, mod_gfsk, blen);
				fast_write_words(&io, dtcm + DSP_TX_BUF_OFFSET, words, (unsigned)((blen + 3) / 4));
				uint32_t sps = (uint32_t)llround(5000.0 / gfsk_br);
				if (sps < 4) sps = 5;
				w32(&io, dtcm + 0x4cu, sps);
				w32(&io, dtcm + 0x50u, (uint32_t)llround((gfsk_dev * 1e3 / fs_mod) * 4294967296.0));
				w32(&io, dtcm + 0x54u, (uint32_t)(blen * 8));
				w32(&io, dtcm + 0x58u, oneshot ? 0u : 1u);
				w32(&io, dtcm + 0x08u, DSP_CMD_MOD_GFSK);
				printf("DSP%u MOD_GFSK: %zu bytes @ %.0f kbps dev=%.0f kHz IF=%.0f kHz\n", band, blen, gfsk_br, gfsk_dev, mod_if_khz);
			} else if (has_lora) {
				uint16_t syms[16] = { 10, 25, 42, 63, 88, 105, 17, 99, 5, 120, 33, 77, 12, 54, 91, 2 };
				uint32_t words[8];
				memcpy(words, syms, sizeof(syms));
				fast_write_words(&io, dtcm + DSP_TX_BUF_OFFSET, words, 8);
				uint32_t osr = (uint32_t)llround(5000.0 / lora_bw);
				if (osr < 4) osr = 10;
				w32(&io, dtcm + 0x18u, 16u);
				w32(&io, dtcm + 0x4cu, (uint32_t)lora_sf);
				w32(&io, dtcm + 0x50u, osr);
				w32(&io, dtcm + 0x54u, ((oneshot ? 0u : 1u) << 16) | ((uint32_t)lora_pre & 0xffffu));
				w32(&io, dtcm + 0x58u, (uint32_t)lora_sw);
				w32(&io, dtcm + 0x08u, DSP_CMD_MOD_LORA);
				printf("DSP%u MOD_LORA: SF%d BW=%.0f kHz (osr=%u) pre=%d sw=0x%02x IF=%.0f kHz\n",
				       band, lora_sf, lora_bw, osr, lora_pre, lora_sw, mod_if_khz);
			} else if (has_fmcw) {
				int32_t f0i = (int32_t)llround((chirp_f0 * 1e3 / fs_mod) * 4294967296.0);
				int32_t dfi = (int32_t)llround(((chirp_f1 - chirp_f0) * 1e3 / (double)wf_n / fs_mod) * 4294967296.0);
				w32(&io, dtcm + 0x44u, (uint32_t)f0i);
				w32(&io, dtcm + 0x48u, (uint32_t)dfi);
				w32(&io, dtcm + 0x4cu, wf_n);
				w32(&io, dtcm + 0x50u, (uint32_t)(fmcw_tri ? 1 : 0));
				w32(&io, dtcm + 0x08u, DSP_CMD_MOD_FMCW);
				printf("DSP%u MOD_FMCW: %.0f..%.0f kHz len=%u tri=%d @ 5.0 Msps\n", band, chirp_f0, chirp_f1, wf_n, fmcw_tri);
			}
			if (rx_out) rx_capture_buf(&d, &io, rx_band, rx_slices, NULL, rx_out);
			else {
				double t_end = now_sec() + duration;
				while (!g_stop && now_sec() < t_end) usleep(10000);
			}
		} else {
			uint32_t period = (rate_msps >= 17.7) ? 0u : (uint32_t)llround(640.0 / rate_msps);
			if (period > 0 && period < 36u) period = 36u;
			double actual_fs = (period == 0) ? (640e6 / 36.02) : (640e6 / (double)period);
			w32(&io, dtcm + 0x14u, period);

			int is_cs8 = (cs8_path != NULL);
			uint32_t *wf = NULL;
			if (cf32_path) wf = load_iq_file(cf32_path, 0, &wf_n, amp, i_trim, q_trim);
			else if (ci16_path) wf = load_iq_file(ci16_path, 1, &wf_n, amp, i_trim, q_trim);
			else if (cs8_path) wf = load_iq_file(cs8_path, 2, &wf_n, amp, i_trim, q_trim);
			else if (has_chirp) wf = gen_chirp(actual_fs, chirp_f0 * 1e3, chirp_f1 * 1e3, wf_n, amp, i_trim, q_trim);
			else if (has_twotone) wf = gen_tone(actual_fs, tone1_khz * 1e3, tone2_khz * 1e3, wf_n, amp, i_trim, q_trim);
			else { (void)has_tone; wf = gen_tone(actual_fs, tone1_khz * 1e3, 0.0, wf_n, amp, i_trim, q_trim); }

			if (wf && wf_n > 0) {
				if (wf_n <= DSP_TX_BUF_MAX_W && !is_cs8) {
					fast_write_words(&io, dtcm + DSP_TX_BUF_OFFSET, wf, wf_n);
					w32(&io, dtcm + 0x18u, wf_n);
					w32(&io, dtcm + 0x08u, oneshot ? DSP_CMD_PLAY_ONCE : DSP_CMD_PLAY_LOOP);
					printf("TX band=%u fs=%.3f Msps samples=%u (%s)\n", band, actual_fs / 1e6, wf_n, oneshot ? "ONCE" : "LOOP");
					if (rx_out) rx_capture_buf(&d, &io, rx_band, rx_slices, NULL, rx_out);
					else {
						double t_end = now_sec() + duration;
						while (!g_stop && now_sec() < t_end) usleep(10000);
					}
				} else {
					/* Continuous unbounded ring stream (32-bit or 2x packed cs8!) */
					w32(&io, dtcm + 0x1cu, RING_MASK);
					w32(&io, dtcm + 0x20u, 0);
					w32(&io, dtcm + 0x24u, 0);
					w32(&io, dtcm + 0x28u, 0);
					unsigned prefill = (wf_n < RING_WORDS - 512u) ? wf_n : (RING_WORDS - 512u);
					uint32_t head = 0;
					for (unsigned off = 0; off < prefill; ) {
						unsigned ch = prefill - off;
						if (ch > WM_HELPER_MAX_WORDS) ch = WM_HELPER_MAX_WORDS;
						fast_ring_push(&io, dtcm, wf + off, ch, &head);
						off += ch;
					}
					w32(&io, dtcm + 0x08u, is_cs8 ? DSP_CMD_PLAY_RING_I8 : DSP_CMD_PLAY_RING);
					double t0 = now_sec();
					unsigned pos = prefill;
					while (!g_stop && pos < wf_n) {
						uint32_t tail = 0;
						r32(&io, dtcm + 0x24u, &tail);
						uint32_t avail = RING_WORDS - (head - tail) - 64u;
						if (avail >= 256u) {
							unsigned ch = wf_n - pos;
							if (ch > avail) ch = avail;
							if (ch > WM_HELPER_MAX_WORDS) ch = WM_HELPER_MAX_WORDS;
							fast_ring_push(&io, dtcm, wf + pos, ch, &head);
							pos += ch;
						} else usleep(100);
					}
					while (!g_stop) {
						uint32_t tail = 0;
						r32(&io, dtcm + 0x24u, &tail);
						if ((int32_t)(head - tail) <= 0) break;
						usleep(500);
					}
					uint32_t und = 0, sent = 0;
					r32(&io, dtcm + 0x28u, &und);
					r32(&io, dtcm + 0x2cu, &sent);
					double dt = now_sec() - t0;
					unsigned total_s = is_cs8 ? (wf_n * 2u) : wf_n;
					printf("RING-%s done: %u samples in %.3f s (%.3f Msps), DSP sent=%u, underruns=%u\n",
					       is_cs8 ? "I8" : "I12", total_s, dt, total_s / dt / 1e6, sent, und);
				}
				free(wf);
			}
		}

		w32(&io, dtcm + 0x08u, DSP_CMD_IDLE);
		tx_dfe_disarm(&io, band);
		if (mode == TX_MODE_ANTENNA) adie_tx_antenna_disable(&io, band);
		else if (mode == TX_MODE_LOOPBACK) adie_loopback_disable(&io, band);
	} else {
		usage();
		rc = 2;
	}

	close(d.fd);
	return rc ? 1 : 0;
}
