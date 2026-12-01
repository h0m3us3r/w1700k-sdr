// SPDX-License-Identifier: MIT
/*
 * w1700k-sigwatchd [--listen ADDRESS] [--port N] [--wifi-host HOST] [--wifi-port N]
 *                  [--ble-dev DEV] [--ble-baud N] [--no-ble] [--no-wifi]
 *                  [--dfs-dev DEV] [--dfs-freq MHZ] [--dfs-dwell MS] [--no-dfs]
 *                  [--rules FILE] [--status FILE]
 *                  [--pcap-replay FILE]
 *
 * Unified counter-surveillance companion daemon for W1700K:
 *   - Subscribes to w1700k-sniffd (:57012) for simultaneous tri-band 802.11 capture (2.4/5/6 GHz + GPS)
 *   - Runs strictly passive BLE scanning on the built-in EFR32MG21 (/dev/ttyS1 BGAPI, zero SCAN_REQ TX)
 *   - Monitors Band-0 WF4 background DFS / RDD radar pulse descriptors via WM patch-SRAM ring
 *     (/dev/w1700k-sdr W1700K_SDR_CTL, zero interference with ICAP0 or Band 1/2 MAC monitoring)
 *   - Executes consolidated signatures (ALPR/Flock/Raven, LE/Axon, Meta glasses, Trackers/DULT,
 *     ASTM F3411 Drone Remote ID, Card Skimmers, RF Attack tools, DFS Radar PRI, custom Watchlist/Allowlist)
 *   - Drives the Eye Spy decaying threat score (-1/60s, 120s cooldown) and Live Scope SPA (:57018).
 */
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sigwatch.h"

static atomic_int g_stopping;

static void on_sig(int sig)
{
	(void)sig;
	atomic_store(&g_stopping, 1);
}

static int run_pcap_replay(struct sw_engine *e, const char *path)
{
	FILE *f = fopen(path, "rb");

	if (!f) {
		fprintf(stderr, "w1700k-sigwatchd: cannot open %s\n", path);
		return 1;
	}
	struct sw_wifi_parser parser;
	uint8_t buf[16384];
	size_t n;

	sw_wifi_parser_init(&parser);
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		sw_wifi_parser_feed(&parser, e, buf, n);
	sw_wifi_parser_free(&parser);
	fclose(f);

	char out[65536];
	struct sw_sb sb;

	sw_sb_init(&sb, out, sizeof(out));
	sw_json_status(e, &sb, "replay", path, "none", "none", 0);
	puts(sb.buf);
	return 0;
}

int main(int argc, char **argv)
{
	const char *listen_addr = "10.77.0.1";
	int port = 57018;
	const char *wifi_host = "10.77.0.1";
	int wifi_port = 57012;
	const char *ble_dev = "/dev/ttyS1";
	int ble_baud = 115200;
	const char *dfs_dev = "/dev/w1700k-sdr";
	int dfs_freq = 0;		/* 0 = auto 5 GHz UNII-2A/2C DFS sweep */
	int dfs_dwell = 500;
	const char *rules_path = "/durable/sigwatch/rules.jsonl";
	const char *status_path = "/run/w1700k-sigwatch/status.json";
	const char *pcap_replay = NULL;
	int enable_wifi = 1, enable_ble = 1, enable_dfs = 1;

	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];

		if (!strcmp(a, "--listen") && i + 1 < argc) {
			listen_addr = argv[++i];
		} else if (!strcmp(a, "--port") && i + 1 < argc) {
			port = atoi(argv[++i]);
		} else if (!strcmp(a, "--wifi-host") && i + 1 < argc) {
			wifi_host = argv[++i];
		} else if (!strcmp(a, "--wifi-port") && i + 1 < argc) {
			wifi_port = atoi(argv[++i]);
		} else if (!strcmp(a, "--ble-dev") && i + 1 < argc) {
			ble_dev = argv[++i];
		} else if (!strcmp(a, "--ble-baud") && i + 1 < argc) {
			ble_baud = atoi(argv[++i]);
		} else if (!strcmp(a, "--dfs-dev") && i + 1 < argc) {
			dfs_dev = argv[++i];
		} else if (!strcmp(a, "--dfs-freq") && i + 1 < argc) {
			dfs_freq = atoi(argv[++i]);
		} else if (!strcmp(a, "--dfs-dwell") && i + 1 < argc) {
			dfs_dwell = atoi(argv[++i]);
		} else if (!strcmp(a, "--no-wifi")) {
			enable_wifi = 0;
		} else if (!strcmp(a, "--no-ble")) {
			enable_ble = 0;
		} else if (!strcmp(a, "--no-dfs")) {
			enable_dfs = 0;
		} else if (!strcmp(a, "--rules") && i + 1 < argc) {
			rules_path = argv[++i];
		} else if (!strcmp(a, "--status") && i + 1 < argc) {
			status_path = argv[++i];
		} else if (!strcmp(a, "--pcap-replay") && i + 1 < argc) {
			pcap_replay = argv[++i];
		} else {
			fprintf(stderr, "w1700k-sigwatchd: unknown option '%s'\n", a);
			return 2;
		}
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

	struct sw_engine *engine = calloc(1, sizeof(*engine));

	if (!engine)
		return 1;
	sw_engine_init(engine, rules_path);

	if (pcap_replay) {
		int rc = run_pcap_replay(engine, pcap_replay);

		sw_engine_destroy(engine);
		free(engine);
		return rc;
	}

	struct sw_wifi_thread wt = { 0 };
	struct sw_ble_thread bt = { 0 };
	struct sw_dfs_thread dt = { 0 };

	if (enable_wifi)
		sw_wifi_start(&wt, engine, wifi_host, wifi_port, &g_stopping);
	if (enable_ble)
		sw_ble_start(&bt, engine, ble_dev, ble_baud, &g_stopping);
	if (enable_dfs)
		sw_dfs_start(&dt, engine, dfs_dev, dfs_freq, dfs_dwell, &g_stopping);

	char wifi_src[96];

	snprintf(wifi_src, sizeof(wifi_src), "%s:%d", wifi_host, wifi_port);
	struct sw_http_cfg hcfg = {
		.listen = listen_addr,
		.port = port,
		.status_path = status_path,
		.wifi_src = enable_wifi ? wifi_src : "disabled",
		.ble_dev = enable_ble ? ble_dev : "disabled",
		.dfs_dev = enable_dfs ? dfs_dev : "disabled",
	};

	int rc = sw_http_run(engine, &hcfg, &g_stopping);

	atomic_store(&g_stopping, 1);
	sw_wifi_stop(&wt);
	sw_ble_stop(&bt);
	sw_dfs_stop(&dt);
	sw_engine_destroy(engine);
	free(engine);
	return rc == 0 ? 0 : 1;
}
