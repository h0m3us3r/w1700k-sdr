# Host Tools & Utilities Reference

All host-side SDR software lives under [`host/`](../host/) and builds with `uv run build.py host` (or individually via `uv run host/build.py stream|spectrum|recv|soapy`). Hardware-tuning and DSP helper tools live under [`tools/`](../tools/).

```text
W1700K (10.77.0.1) ──UDP 7700──▶ w1700k-stream ──/dev/shm/w1700k-stream──┬──▶ w1700k-spectrum (browser UI :8073)
                                                                         ├──▶ sdr-recv (.ci16 recordings)
host/bin/w1700k ──SSH──▶ mt7996-ctl / mt7996-stream                      └──▶ libw1700kSupport.so (SoapySDR / GNU Radio)
```

---

## 1. Host Controller (`host/w1700k/`)

Python 3.10+ stdlib-only package (`host/bin/w1700k` or `PYTHONPATH=host python3 -m w1700k`) that loads MT7996 firmware, controls streaming, and sends RF commands over a shared SSH ControlMaster connection. Every operation is a firmware command; the host never writes raw radio registers directly.

### Configuration (`~/.config/w1700k/config.json`)

Override path with `$W1700K_CONFIG` or `--config`. Every key is optional:

| Key | Default | Description |
| --- | --- | --- |
| `unit.host`, `unit.user`, `unit.ssh_key`, `unit.known_hosts` | `192.168.1.1`, `root`, SSH defaults | SSH connection target and host-key verification |
| `unit.bin_dir`, `unit.module` | `/usr/sbin`, `/lib/modules/w1700k_sdr.ko` | Unit-side binaries and driver path (change to `/tmp/w1700k` after `w1700k push`) |
| `eeprom` | Auto-read from unit's `calibration` partition | Optional path to 16 KiB MT7996 calibration EEPROM (`~/.config/w1700k/eeprom.bin` or unit backup) |
| `firmware_dir` | `<repo>/firmware/build` | Built firmware directory (`firmware.json` + `.bin` containers) |
| `export.interface`, `src_ip`, `dst_ip` | `eth1`, `10.77.0.1`, `10.77.0.10` | 10 GbE export link endpoints |
| `export.dst_mac` | Local MAC holding `dst_ip` | When unset, verifies local MTU fits the stream before starting |
| `export.port`, `export.ports` | `7700`, `8` | UDP destination port and source-port spread count |
| `export.link_mbps` | Negotiated `eth1` speed | Caps stream bitrate calculation (e.g., for slower USB bridges) |
| `export.packing` | Automatic | Force `raw`, `half`, `full`, `split`, `16`, `14`, `8`, or `7` |
| `export.piece` | Whole slices (jumbo) | Max payload bytes per datagram (`256..8192`; use `1456` for 1500-byte MTU) |
| `export.service` | `/w1700k-stream` | Local `w1700k-stream` shared memory name (`null` if streaming to another host) |

### CLI Commands

| Command | Description |
| --- | --- |
| `load [--band B]` | Stops any on-unit sniffer, verifies ROM SHA-256, downloads firmware + EEPROM, brings up all 3 bands (~2 s) |
| `band B [--rate RATE] [--lo FREQ]` | Select band (`0`=2.4G, `1`=5G, `2`=6G), rate (`40`, `80`, `160`, `320`, or `640/2` on band 2), or LO |
| `start [--packing P] [--channels 2]` | Start UDP IQ export (packing auto-selected from link speed; `--channels 2` enables coherent 2-chain RX) |
| `stop` | Stop streaming cleanly |
| `status [--rf]` | Print receiver state (`/tmp/w1700k-state.json`); `--rf` queries live synthesizer, filter, and gain |
| `tune FREQ [--keep-phase \| --relock]` | Retune active band LO mid-stream (e.g., `5250M`, `2.442G`, `2441.000123M`) |
| `rephase [--chain N]` | Restart one chain's LO path (default chain 1) to flip 180° two-channel phase ambiguity |
| `gain --agc` / `gain --lna 0..4 --lpf 0..9` | Enable hardware AGC or pin manual LNA (~6 dB steps) and LPF (~2 dB steps) |
| `filter 20\|40\|80\|160\|320\|auto` | Set analog anti-alias filter bandwidth (`auto` tracks sample rate) |
| `trim 0..31` | Adjust analog filter RC trim |
| `occupancy [--seconds S] [--per-second N] [--threshold DB] [--keep]` | Run on-chip MT7996 DSP core 0 spectrum occupancy measurement beside the live stream |
| `gps status\|on\|off\|check\|pty` | Control/stream the AG3352 GPS receiver (see [ble-zigbee-and-gps.md](ble-zigbee-and-gps.md)) |
| `efr32 status\|on\|off\|identify\|pty` | Control/stream the EFR32MG21 BLE/Zigbee radio (see [ble-zigbee-and-gps.md](ble-zigbee-and-gps.md)) |
| `serve` | Newline-delimited JSON control server on stdin/stdout (used by `w1700k-spectrum` and SoapySDR) |
| `push [--from DIR] [--to DIR]` / `fw` | Development helpers: push driver/clients to `/tmp/w1700k` or inspect WM/WA status blocks |

### Bands, Packing, Occupancy & Two-Channel Coherence

- **Default Band Settings:** Band 0 (MT7976, `2442 MHz`), Band 1 (MT7977, `5250 MHz`), Band 2 (MT7977, `6105 MHz`), all at `320 Msps` / `320 MHz` filter. Band 0's 320 MHz filter uses a widened 160 MHz trim clamped away from oscillation. Synthesizer grid steps are `2.98 Hz` (2.4 GHz) and `11.92–14.31 Hz` (5/6 GHz); unit lock edges are probed at load (~`2.08–2.75 GHz` and `4.65–7.58 GHz`).
- **On-Chip Occupancy (`w1700k occupancy`):** Copies 8 KiB chunks via MEM_DMA into DSP core 0 (0.37 ms/snapshot, 40–100 snapshots/s beside a live stream with zero loss), learns the quiet-noise shape from the first 64 snapshots, and reports 64 frequency bins (`busy`, `strong`, `mean_dbfs`, `max_dbfs`, `noise_dbfs`) plus per-20 MHz Wi-Fi channel rollups. Refused in 2-channel mode.
- **Coherent Two-Channel RX (`start --channels 2`):** Samples chains 0 and 1 simultaneously up to `160 Msps` each (costs 2× single-channel bandwidth; pins gain to `LNA 2, LPF 5` unless manually set). Mid-stream `tune` keeps the PLL lock (and inter-channel phase within 1–6°) within `±16 MHz` (`±12 MHz` on 2.4 GHz, not crossing `5926 MHz`). Full relocks introduce a random 180° phase flip; [`tools/two_channel.py`](../tools/two_channel.py) (`measure`, `watch`, `align [--follow]`) measures gain/phase/delay and automatically rephases chain 1 back to a learned reference (`~/.config/w1700k/phase-reference.json`).
- **Multi-Client Coordination & `w1700k serve`:** State is shared via `/tmp/w1700k-state.json` on the unit; `w1700k serve` polls every 2 s and emits `{"event":"state",...}`, `{"event":"progress",...}`, and `{"event":"log",...}` alongside request replies (`status`, `load`, `configure`, `start`, `stop`, `tune`, `rephase`, `gain`, `filter`, `filter_follow`, `occupancy`).

---

## 2. Host Stream Receiver (`host/stream/`)

`w1700k-stream` is the single host process that receives the unit's UDP export, reorders/unpacks slices, validates export integrity, and publishes complex `int16` IQ to POSIX shared memory (`/dev/shm/w1700k-stream`, owner-only permissions) for any number of simultaneous consumers.

```sh
uv run host/build.py stream   # or CXXFLAGS="-O3 -march=native" uv run host/build.py stream
host/stream/build/w1700k-stream --bind 10.77.0.10 --port 7700 --report 2
```

| Option | Default | Description |
| --- | --- | --- |
| `--bind IP`, `--port N` | `10.77.0.10`, `7700` | Listen IP and UDP port |
| `--unit IP` | Any | Restrict accepted packets to one source IP (`10.77.0.1`) |
| `--rx-threads N`, `--workers N` | `8`, `6` | `SO_REUSEPORT` UDP receiver threads and unpack/flatten workers |
| `--ring-mib N`, `--receive-mib N` | `512`, `1024` | Shared-memory output ring (0.42 s at 320 Msps) and reorder ring sizes |
| `--name NAME` | `/w1700k-stream` | POSIX shared-memory name |
| `--report S` | `0` | Print JSON health counters every `S` seconds |
| `--share-irq-cpu`, `--deep-idle`, `--own-priority` | Off | Disable automatic IRQ-CPU avoidance, `/dev/cpu_dma_latency` wake lock, or `nice -10` elevation |
| `--measure-plans` | Off | Benchmark and cache FFTW wisdom (`$XDG_CACHE_HOME/w1700k/stream-fftwf-wisdom`) |

- **Wire Formats & Integrity:** Accepts lossless `SDR1` (`8192 B` raw 14-bit or `7168 B` 28-bit packed), SoC-reduced `SDR2` (`16/14/8/7`-bit per I/Q pair with per-slice scale), `split` (radio-reduced `3588 B` + SoC-reduced `SDR2`), and fragmented `--piece` slices. Checks spare bits (`spare_words`) and ring-lap repeats (`stale_slices`, `stale_lines`).
- **Shared-Memory ABI (`host/stream/include/w1700k_stream.h`, v2):** 4 KiB header + 64-bit per-slot tags (`TAG_EVENT`, `TAG_LOST`, `TAG_FLAT`) + `2048` complex `int16` samples per slot (full scale `8192`). In two-channel runs, each slot carries `1024` samples of channel 0 followed by `1024` samples of channel 1.
- **Passband Roll-Off Correction (`flatten`):** Zero-phase 129-tap Kaiser FIR applied via overlap-save 2048-pt FFTs (flat within `0.15 dB` to `0.95×` Nyquist; skipped automatically on `640/2` or narrow analog filters). Background `--measure-plans` auto-upgrades FFTW from estimated to measured plans.

---

## 3. Live Spectrum & Waterfall UI (`host/spectrum/`)

`w1700k-spectrum` reads `/dev/shm/w1700k-stream`, computes multi-threaded FFTW spectra (up to 262,144-pt at 100 FPS), serves an embedded browser UI over HTTP + permessage-deflate WebSocket (`/ws`), and drives `w1700k serve` for live RF control.

```sh
uv run host/build.py spectrum
PATH="$PWD/host/bin:$PATH" host/spectrum/build/w1700k-spectrum --listen 127.0.0.1:8073
```

| Option | Default | Description |
| --- | --- | --- |
| `--listen ADDR:PORT` | `127.0.0.1:8073` | Bind address (`0.0.0.0:8073` enables automatic access-token protection) |
| `--host NAME`, `--allow-origin URL`, `--behind-proxy` | — | Host/Origin validation and reverse-proxy `X-Forwarded-Host` support |
| `--no-token` | Off | Disable access-token requirement when listening beyond loopback |
| `--controller CMD` / `--no-controller` | `w1700k serve` | Control process command, or pure passive viewer mode |
| `--stream NAME`, `--fft-threads N` | `/w1700k-stream`, `4` | Shared memory object and `nice 15` FFT worker count |
| `--web DIR` | Built-in | Serve web assets from disk for UI development |
| `--dump-dir DIR`, `--dump-seconds S` | `/tmp`, `0.3` | Destination and length of `kill -USR1` raw `.bin` + `.json` IQ snapshots |

- **Security:** Enforces strict `Host` / `Origin` checks (returning `421` to DNS-rebinding attempts). Beyond loopback, generates a random per-start bearer/query/cookie token (or uses `W1700K_SPECTRUM_TOKEN`, ≥16 chars) unless `--no-token` is passed. Use SSH port forwarding or a TLS reverse proxy on untrusted networks.
- **Two-Channel Views:** Supports Channel 0, Channel 1, or Both (overlaid or side-by-side spectrum & waterfall).

---

## 4. IQ Stream Recorder (`host/recv/`)

`sdr-recv` (GPL-2.0-only) records complex `int16` IQ directly from `w1700k-stream`'s shared memory ring (or counts slices without writing to disk):

```sh
uv run host/build.py recv
host/recv/build/sdr-recv --seconds 10 --out capture.ci16
```

Options: `--stream /w1700k-stream`, `--seconds 10`, `--idle-ms 1000`, `--wait 120`, `--out PATH`, `--capacity-mib 4096`, `--report 10`. Lost slices are zero-filled to preserve sample time; firmware events are omitted; metadata is written to `PATH.json`. In 2-channel mode, samples are interleaved per sample time (`I0, Q0, I1, Q1`).

```python
import json, numpy as np
meta = json.load(open('capture.ci16.json'))
raw = np.fromfile('capture.ci16', dtype=np.int16)
iq = (raw[0::2].astype(np.float32) + 1j * raw[1::2].astype(np.float32)) / 8192.0
```

---

## 5. SoapySDR Module (`host/soapy/`)

Exposes the W1700K as `driver=w1700k` to GNU Radio (`gr-soapy`), `SoapySDRUtil`, and any SoapySDR client by reading `/dev/shm/w1700k-stream` and controlling `w1700k serve`:

```sh
uv run host/build.py soapy
sudo "$(command -v uv)" run host/build.py soapy --install   # or export SOAPY_SDR_PLUGIN_PATH=$PWD/host/soapy/build
export W1700K_CONTROLLER="$PWD/host/bin/w1700k serve"

SoapySDRUtil --find="driver=w1700k"
SoapySDRUtil --args="driver=w1700k" --rate=160e6 --direction=RX
python3 host/soapy/examples/gnuradio_capture.py --freq 5250e6
```

- **Capabilities:** 1 or 2 RX channels (`CS16` native full-scale `8192`, or `CF32`), rates `40 / 80 / 160 / 320 Msps`, antennas `2.4G / 5G / 6G`, `LNA` (`0–24 dB`) & `LPF` (`0–18 dB`) or AGC, analog bandwidth `20–320 MHz` (`0` = auto), settings `flatten` and `capture_640`, and live status sensors.
- **Full-Duplex TX (`--with-tx` images):** Pass `tx_host=<ip>` (or `tx=true`, defaulting to `10.77.0.1`) with optional `tx_port=7701`, `tx_ctl_port=7702`, and `tx_mode=loopback|digital` (defaulting strictly to `loopback`, ePA OFF) to enable `SOAPY_SDR_TX` channel 0 (`CS8` / `CS16` / `CF32`, `0.05–17.78 Msps`, `TX_DIGITAL` gain `-16.0..+15.875 dB`, `2.4G / 5G / 6G`) backed by `w1700k-txd`. Combine with `controller=none,service=none` for pure TX without running `w1700k-stream`. See [tx-sdr.md](tx-sdr.md#7-sdr-ecosystem-tx-api--network-server).
- **Device Arguments:** `stream=/w1700k-stream`, `packing=<mode>`, `controller=none` (read-only listener), `service=none` (do not auto-launch `w1700k-stream`), plus optional `tx_host`, `tx`, `tx_port`, `tx_ctl_port`, `tx_mode`. External commands are configured strictly via environment variables (`W1700K_CONTROLLER`, `W1700K_STREAM_SERVICE`), never via device arguments (safe under SoapyRemote).
- **Gap Semantics:** Lost or overwritten slices return `SOAPY_SDR_OVERFLOW` with monotonic sample-clock timestamps rather than silent zero-padding.

---

## 6. Host NIC & DSP Helper Tools (`tools/`)

### 5 GbE USB Adapter (`tools/r8152-rtl8159/`)

Hosts without native 10 GbE can use a Realtek **RTL8159** USB 3.2 adapter (`0bda:815a`, ~USD $55–80), which links at **5 Gbit/s** (~18 s negotiation) and carries **160 Msps lossless** (`full`) and **320 Msps `split` 14-bit** (`0.00003%` loss over a 9 h 23 min run with the spectrum UI open).

- **Out-of-tree driver (GPL-2.0-only, Linux v7.3 `r8152.c`):** Needed on older kernels that fall back to `cdc_ncm` (1504 MTU cap):
  ```sh
  uv run tools/r8152-rtl8159/build.py
  sudo "$(command -v uv)" run tools/r8152-rtl8159/build.py install
  ```
- **Missing `rtl_nic/rtl8159-1.fw`:** Logged as `-2` when absent from `linux-firmware`; the adapter still binds and runs cleanly at 5 Gbit/s with jumbo MTU `9216`.
- **Host setup:** Always run `sudo init/host/link keep IFACE 10.77.0.10/24 9216` — this persists MTU 9216 in NetworkManager, pins the USB controller IRQ to a dedicated CPU, enables RPS across other CPUs, grants `/dev/cpu_dma_latency` to prevent deep-idle drops at 40/80 Msps, and grants `hard nice -10` for `w1700k-stream`. Avoid running `ethtool -G` or `ethtool -C` while streaming.
- **Benchmarks:** Use `uv run build.py sweep` (`tools/unit_sweep.py`), `uv run build.py bench` (`tools/host_bench.py`), and `tools/host_rx_trial`.

### MT7996 DSP MEM_DMA Harness (`tools/dsp/`)

Standalone benchmark harness (`wm-dma.c`, `dma_bench.py`, `capture.py`, `build.py`, `load.py`) validating the MEM_DMA (`0x58000000`) copy path from the ICAP capture pool (`0xe0400000`) into DSP0 DTCM (`0x8620d000..0x8620efff`) — measured at **7.2–8.8 µs** per 8 KiB chunk vs 352 µs scalar copy. That path now powers production on-chip occupancy in `firmware/dsp/`. Always restore normal firmware via `host/bin/w1700k load --band 0` after running `tools/dsp/` trials.
