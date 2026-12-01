# W1700K SDR Build, Install & Wideband IQ Quickstart

A concise end-to-end guide for building the W1700K SDR system images (all on-unit sniffer daemons, the single HTTP Control Hub, and the Wideband SDR launcher), installing onto a stock Gemtek W1700K/W1700K2, pushing fast SSH updates, and reading wideband IQ or protocol streams on your host.

For full technical details, see [services.md](services.md), [host-tools.md](host-tools.md), and [platform-and-firmware.md](platform-and-firmware.md).

---

## 1. Prerequisites

- **Hardware**
  - Gemtek W1700K or W1700K2
  - Ethernet cable from host to `lan3` (management port, `192.168.1.1`)
  - Ethernet cable from host to `eth1` (10 GbE IQ export / sniffer / Control Hub port, `10.77.0.1`)
  - 3.3 V USB-UART serial adapter (`115200 8N1`) — required only for the initial install, kernel updates, or NAND backup/restore
- **Host**
  - [`uv`](https://docs.astral.sh/uv/) (Python 3.10+) — runs both `build.py` and the cross-platform installer `init/install.py` on **Linux, macOS, and Windows** (PEP 723 handles `pyserial` automatically)
  - OpenSSH key pair (`~/.ssh/id_ed25519.pub`, `id_ecdsa.pub`, or `id_rsa.pub`)
  - On native Linux: `gcc`, `g++`, `clang` (≥ 17), `lld`, `make`, `git`, `patch`, `perl`, `rsync`, `bc`, `cpio`, `unzip`, `xxd`, `go` (for `esb-video`), optional `upx` (compresses `w1700k-esb-videod` for OTA rootfs margin), `libfftw3-dev`, `zlib1g-dev`, `libssl-dev`, GNU coreutils `install`, and optionally `libsoapysdr-dev` for SoapySDR / GNU Radio
  - On macOS/Windows (or to avoid installing native Buildroot deps): Docker or Podman (`build.py` and `init/install.py` automatically use `platform/docker/Dockerfile` when local Linux/SquashFS tools aren't present; on macOS you can also `brew install squashfs` for native rootfs provisioning)

---

## 2. Build Everything

The build supports **two explicit paths**:
- **Without TX (`--without-tx`, default):** Receive-only unit image. Builds all RX sniffers, the Control Hub, Wideband SDR stream, and host tools; omits `w1700k-txd`, `w1700k-tx`, `/etc/w1700k/tx.conf`, and its `/etc/inittab` entry completely.
- **With TX (`--with-tx` or `W1700K_TX=1`):** Full-duplex image. Adds `services/tx/` (`w1700k-txd`, `w1700k-tx`, `/etc/w1700k/tx.conf`, and `/etc/inittab` entry). TX remains **disabled on boot (`TX_ENABLE=0`)** and defaults to **non-radiating on-die loopback (`TX_MODE=loopback`, ePA OFF)**.

From the repository root:

```sh
# Receive-only build (default — no TX binaries or configs in rootfs):
uv run build.py

# Full-duplex build (includes services/tx in unit images and host tools):
uv run build.py --with-tx
```

- The first build downloads ~500 MB of SHA-256-pinned sources and compiles the Buildroot cross-toolchain (~10 minutes on a multi-core machine). Incremental builds take seconds.
- Switching between `--without-tx` and `--with-tx` cleanly adds or removes TX files from the staged overlay and rebuilds `rootfs.squashfs`.
- Limit parallelism with `--jobs N` (or `JOBS=N`).
- Useful targeted commands:

```sh
uv run build.py sdr rootfs images             # RX-only unit daemons + SquashFS rootfs + update bundle
uv run build.py sdr rootfs images --with-tx   # same, including w1700k-txd / w1700k-tx
uv run build.py host                          # rebuild host stream/spectrum/recv/SoapySDR tools only
uv run build.py check                         # run full test suite -> tests/build/report.html
```

Built images are written to `platform/build/images/`:
- `w1700k-loader.itb` — U-Boot loader
- `w1700k-system.itb` — Linux kernel + device tree FIT
- `rootfs.squashfs` — read-only zstd SquashFS root filesystem
- `w1700k-update.tar` — signed-manifest update bundle for SSH flashing

---

## 3. Host Network Setup (Once)

Configure the management link (`lan3`), the 10 GbE export / Control Hub link (`eth1`), and UDP socket buffer headroom for high-rate wideband IQ:

```sh
# Management port (to unit's lan3 -> 192.168.1.1)
sudo init/host/link up IFACE_MGMT
sudo init/host/tftp-forward enable IFACE_MGMT   # redirects stock U-Boot UDP 69 -> 7071
                                                # (omit if using --stock-transport serial)

# 10 GbE export / sniffer / Control Hub port (to unit's eth1 -> 10.77.0.1)
sudo init/host/link keep IFACE_10G 10.77.0.10/24 9216

# Recommended on Linux hosts for zero-drop 160–320 Msps UDP IQ capture:
sudo sysctl -w net.core.rmem_max=67108864
```

> **Tip:** The unit runs `w1700k-dhcp` on both `eth1` (`10.77.0.100–199`) and `lan3` (`192.168.1.100–199`) with no default route/DNS, so a laptop plugged into either port automatically gets an IP for SSH and the Control Hub. For Wideband SDR UDP streaming, either keep the conventional host IP `10.77.0.10/24` (with MTU `9216` for jumbo slices) or enter your laptop's `10.77.0.x` IP in the Hub's Wideband SDR card.

---

## 4. Install or Update the Device

### A. First-Time Install (from Stock Firmware — Serial + `lan3`)

`uv run init/install.py` (cross-platform PEP 723 script for **Linux, macOS, and Windows**; `init/install` also works directly on Linux/macOS) backs up the entire stock NAND and MT7996 calibration EEPROM to `~/.local/share/w1700k/units/<SERIAL>/`, embeds your SSH public key, flashes our U-Boot + Linux + rootfs into the first firmware slot, and leaves the second stock slot untouched:

```sh
# Linux, macOS, or Windows (uv resolves pyserial automatically via PEP 723):
uv run init/install.py --list-ports       # see detected COMx / /dev/cu.* / /dev/ttyUSB* ports
uv run init/install.py                    # power the unit on when prompted (~5 minutes)
# Optional opt-in: enable EFR32 BLE (/dev/ttyS1) and/or AG3352 GPS (/dev/ttyS2) during install:
uv run init/install.py --enable-ble --enable-gps
```

- **Windows & macOS:**
  - Set a static IPv4 address **`192.168.1.10`** (subnet mask `255.255.255.0`) on the Ethernet adapter cabled to `lan3` (e.g., on macOS `sudo ifconfig enX 192.168.1.10 netmask 255.255.255.0 up`, or in Windows Network Connections / PowerShell `New-NetIPAddress`).
  - Defaults automatically to `--uart auto` (picks a single USB-UART adapter, or pass `--uart COM4` / `--uart /dev/cu.usbserial-*`) and `--stock-transport serial` (Kermit over UART for the two small stock images, then unprivileged UDP 7070 TFTP — **no root/admin, port 69, or `tftp-forward` needed**).
  - Per-unit `rootfs.squashfs` provisioning uses native `squashfs-tools` on macOS if installed (`brew install squashfs`), or automatically falls back to the same Docker/Podman build container (`w1700k-sdr-build`) used by `uv run build.py` on Windows and macOS.
- **Linux:**
  - Defaults to `--uart /dev/ttyUSB0` and `--stock-transport tftp` (or pass `--stock-transport serial` to skip `tftp-forward` / UDP 69, and `--uart auto` if using another port).
- Pass `--backup-only` to take the NAND backup without writing anything.
- Verify SSH access once booted:

```sh
ssh root@192.168.1.1
```

### B. Subsequent Updates Over SSH (No Serial Needed)

When you rebuild the daemons, web SPAs, or unit scripts, you can flash over **either** `10.77.0.1` (`eth1` — no cable swap!) or `192.168.1.1` (`lan3`):

```sh
uv run build.py sdr rootfs images                     # add --with-tx for the TX image
uv run init/flash.py --rootfs --ssh --device-ip 10.77.0.1   # over eth1 (~1 minute, auto-confirms)
# or over lan3 (192.168.1.1):
uv run init/flash.py --rootfs --ssh
# On W25N04LV (256 KiB-block NAND) units where /durable holds ~11.6 MiB free:
uv run init/flash.py --rootfs --ssh --no-rollback --device-ip 10.77.0.1
```

- Both `eth1` (`10.77.0.100–199`) and `lan3` (`192.168.1.100–199`) serve subnet-only DHCP leases (no router/DNS) and accept SSH on port 22.
- By default, our U-Boot keeps `rootfs.old` beside `rootfs.new` in `/durable` and automatically rolls back to the previous rootfs if a new image fails to boot or is not confirmed.
- **W25N04LV 256 KiB-block NAND (`--no-rollback`):** On W1700K2 units equipped with the W25N04LV NAND, UBIFS metadata on the 28 MiB `durable` partition leaves ~11.6 MiB usable—enough for `rootfs.new` (~6.3–6.5 MiB), but not two simultaneous rootfs copies. Pass `--no-rollback` (works with `--rootfs --ssh`, `--ssh`, and `--bundle`) to stage `rootfs.new` without keeping `rootfs.old`. U-Boot still SHA-256-verifies `rootfs.new` before and after writing NAND, but if the new rootfs fails to come up over SSH, recovery requires the serial console (`init/flash.py --rootfs`).
- Use `uv run init/flash.py --ssh --device-ip 10.77.0.1` to update both loader and rootfs in one reboot, or `--system` (over serial) when updating the Linux kernel FIT itself.

### C. Restoring Stock Firmware

```sh
init/restore
```

---

## 5. Using the Control Hub, SPAs & Daemons

Once the unit boots, the **Control Hub** (`w1700k-hubd`) is always listening on `http://10.77.0.1/` (it never opens `/dev/w1700k-sdr`, so it stays available while switching modes).

| Service | URL / Command | Notes |
| --- | --- | --- |
| **Control Hub (Launcher)** | `http://10.77.0.1/` | Launch/stop any service or Wideband SDR stream, monitor live status & 5 s CPU usage, toggle GPS and EFR32 BLE power/boot (`--keep`), jump to each SPA, or free the radio |
| **802.11 Wi-Fi Sniffer** | `nc 10.77.0.1 57012 \| wireshark -k -i -` | Active at boot by default (`w1700k-sniffer`); simultaneous tri-band 2.4/5/6 GHz PCAPng (PPI/radiotap + GPS) |
| **Counter-Surveillance (SigWatch)** | `http://10.77.0.1:57018/` | Companion to `sniffer` + passive EFR32MG21 BLE (`w1700k-sigwatch start`); ALPR, LE, smart glasses, trackers, Drone Remote ID & custom rules |
| **GNSS / GPS Viewer** | `http://10.77.0.1:57019/` | Independent of MT7996 (`w1700k-gpsview start`); AG3352Q skyplot, WAAS/SBAS, RTK RTCM3 (`TCP :57020`), NMEA mirror (`127.0.0.1:57021`), 1 Hz AGC & L1 Jamming scanner |
| **ExpressLRS 2.4 GHz SPA** | `http://10.77.0.1:57013/` | Launch from Hub or `ssh root@10.77.0.1 w1700k-elrs start` |
| **nRF24 / ESB / XN297 SPA** | `http://10.77.0.1:57015/` | Launch from Hub; live controls (`Legacy`, `XN297`, `CRC-8`, `Gain`, `Filter 320/160 MHz`), Wireshark PCAP-over-IP on `10.77.0.1:57014` (`services/esb/tools/esb.lua`); see [services.md](services.md) |
| **ESB Video Monitor** | `http://10.77.0.1:57017/` | Optional companion to `esb` (off at boot, toggleable from Hub or `w1700k-esb-video start`); live 4:2:0 JPEG video wall over `unix:///tmp/esb.sock` |
| **DJI OcuSync DroneID SPA** | `http://10.77.0.1:57016/` | Launch from Hub or `ssh root@10.77.0.1 w1700k-droneid start` |
| **RF Spectrum Analyzer SPA** | `http://10.77.0.1:57022/` | Launch from Hub or `ssh root@10.77.0.1 w1700k-spectrum start` (viewer-gated, ~0% idle CPU) |
| **Wideband SDR IQ Stream** | Launch from Hub (`http://10.77.0.1/`) or `w1700k-sdr start` | Exports 40–320 Msps IQ on 2.4 / 5 / 6 GHz to `10.77.0.10:7700` (see Section 6 below) |
| **Full-Duplex TX SDR** *(`--with-tx` only)* | `ssh root@10.77.0.1 w1700k-tx ...` | Off at boot (`TX_ENABLE=0`), loopback ePA OFF default; TCP/UDP `:7701` (IQ) & TCP `:7702` (JSON); see [tx-sdr.md](tx-sdr.md) |

### Unit Configuration & SSH CLI

Default unit configs live in `platform/rootfs/overlay/etc/w1700k/` before building (`hub.conf`, `sdr.conf`, `sniffer.conf`, `sigwatch.conf`, `gpsview.conf`, `elrs.conf`, `esb.conf`, `esb-video.conf`, `droneid.conf`, `spectrum.conf`, `network.conf`, and `tx.conf` on `--with-tx` builds). By default `droneid.conf` uses `DRONEID_BAND=auto` (auto-hopping 2.4 and 5.8 GHz); set `DRONEID_BAND=0` or `1` to pin a single band.

```sh
# CLI control on the unit over SSH (mirrors the Control Hub buttons):
ssh root@10.77.0.1 w1700k-elrs start
ssh root@10.77.0.1 w1700k-esb start
ssh root@10.77.0.1 w1700k-esb-video start
ssh root@10.77.0.1 w1700k-droneid start
ssh root@10.77.0.1 w1700k-spectrum start
ssh root@10.77.0.1 w1700k-sniffer start
ssh root@10.77.0.1 w1700k-sdr start
ssh root@10.77.0.1 w1700k-tx start         # --with-tx builds only (loopback, ePA OFF)
ssh root@10.77.0.1 w1700k-hub status
```

---

## 6. Launching & Reading the Wideband SDR Stream

The MT7996 streams up to **320 Msps** of 14-bit complex IQ across **2.4 GHz (band 0)**, **5 GHz (band 1)**, and **6 GHz (band 2)** over `eth1` UDP (`10.77.0.1` → `10.77.0.10:7700`).

### Step 1 — Start the Host Stream Receiver (`w1700k-stream`)

On your host, start `w1700k-stream` first (or at any time — it waits for packets and re-syncs automatically). It receives the unit's UDP export, reorders/unpacks slices, and publishes complex `int16` IQ to POSIX shared memory (`/dev/shm/w1700k-stream`) so **multiple host tools can read the exact same stream simultaneously**:

```sh
# Build host tools if not already built:
uv run build.py host

# Receive UDP IQ on 10.77.0.10:7700 and publish to /dev/shm/w1700k-stream:
host/stream/build/w1700k-stream --bind 10.77.0.10 --port 7700 --report 2
```

- `--report 2` prints a JSON health line every 2 seconds (`slices`, `lost`, `socket_drops`, `overruns`, `reduced`).
- If you see `socket_drops`, increase the kernel receive buffer (`sudo sysctl -w net.core.rmem_max=67108864`).
- For a slower host or concurrent spectrum + recording at 320 Msps, enlarge the shared ring with `--ring-mib 1024`.

### Step 2 — Launch the Stream on the Unit

You can start the unit's Wideband SDR stream in **either** of two fully interoperable ways:

- **Option A — From the Control Hub (`http://10.77.0.1/`)**
  1. Scroll to the **Wideband SDR IQ Stream** card.
  2. Pick **Band** (`0` = 2.4 GHz, `1` = 5 GHz, `2` = 6 GHz), **Sample Rate** (`40`, `80`, `160`, or `320` Msps), optional **LO MHz** (leave blank for band default), **Packing** (`auto` chooses `raw`/`full`/`half`/`split`/`16`/`14`/`8`/`7` from the link speed & MTU), and **Host Target IP** (`10.77.0.10`).
  3. Click **Launch**. This stops any running on-unit sniffer, loads firmware & calibration, brings up all three bands, starts `mt7996-stream`, and writes a controller-compatible `/tmp/w1700k-state.json` so host CLI and spectrum controls can attach immediately.
- **Option B — From the Host CLI (`host/bin/w1700k`)**
  ```sh
  host/bin/w1700k load                       # stops any unit sniffer, loads FW, probes lock edges
  host/bin/w1700k band 1 --rate 320 --lo 5250M
  host/bin/w1700k start                      # starts UDP IQ export to 10.77.0.10:7700
  ```

> **Non-jumbo (1500-byte MTU) links:** If your host NIC or switch cannot do MTU 9216, set `SDR_PIECE=1456` in `/etc/w1700k/sdr.conf` (or `"export": {"piece": 1456}` in `~/.config/w1700k/config.json`).

### Step 3 — Read & Consume the Wideband IQ Stream

Once `w1700k-stream` is running and the unit is streaming, attach **any combination** of these consumers at the same time:

#### A. Live Spectrum & Waterfall Web UI (`w1700k-spectrum`)

```sh
# Make sure host/bin is on PATH so w1700k-spectrum can invoke `w1700k serve` for live RF controls:
PATH="$PWD/host/bin:$PATH" host/spectrum/build/w1700k-spectrum
# Open http://127.0.0.1:8073/ in your browser
```

- Provides real-time FFT spectrum, waterfall, LO tuning (scroll/click/type), band & sample-rate switching, analog anti-alias filter selection, gain/AGC control, and roll-off flattening.
- Use `--no-controller` for a pure passive viewer (e.g., if SSH to `192.168.1.1` is not connected and you launched the stream from the Control Hub over `eth1` only).
- Send `kill -USR1 $(pidof w1700k-spectrum)` to dump a 0.3 s IQ snapshot to `/tmp/w1700k-dump-<ms>.bin` + `.json`.

#### B. Record Raw IQ to Disk (`sdr-recv`) & Read in Python / NumPy

```sh
# Record 5 seconds of complex int16 IQ to capture.ci16 (+ metadata capture.ci16.json):
host/recv/build/sdr-recv --seconds 5 --out capture.ci16
```

Each `.ci16` file stores interleaved little-endian `int16` pairs `[I0, Q0, I1, Q1, ...]` on the 14-bit converter scale (`-8192 .. +8191`, full scale `8192`). Load it directly in Python/NumPy:

```python
import json, numpy as np

meta = json.load(open('capture.ci16.json'))
raw = np.fromfile('capture.ci16', dtype=np.int16)
iq = (raw[0::2].astype(np.float32) + 1j * raw[1::2].astype(np.float32)) / 8192.0
print(f"Loaded {len(iq):,} samples (lost slices: {meta.get('lost_slices', 0)})")
```

You can also replay any `.ci16` recording offline through the unit's protocol decoders on your host:

```sh
services/sniffer/build/host/w1700k-sniffd --replay capture.ci16 --ci16 --rate 160 --lo 2442e6 --write out.pcapng
services/elrs/build/host/w1700k-elrsd --replay capture.ci16 --ci16 --rate 160 --lo 2437.9e6
services/esb/build/host/w1700k-esbd --replay capture.ci16 --ci16 --rate 160 --lo 2462.5e6 --legacy --write out.pcap
services/esb-video/build/host/w1700k-esb-videod -pcap-file out.pcap -listen :57017
services/droneid/build/host/w1700k-droneidd --replay capture.ci16 --ci16 --rate 160 --lo 2442e6
```

#### C. Live RF Tuning & Control from the Host CLI (`host/bin/w1700k`)

Even when the stream was launched from the Control Hub, `host/bin/w1700k` attaches seamlessly via `/tmp/w1700k-state.json`:

```sh
host/bin/w1700k status                   # show band, LO, sample rate, packing, synth lock
host/bin/w1700k tune 5785M               # retune LO mid-stream (2.09–2.75 GHz / 4.65–7.58 GHz)
host/bin/w1700k band 0 --rate 160 --lo 2442M
host/bin/w1700k gain --lna 2 --lpf 5     # or --agc
host/bin/w1700k filter 160               # 20|40|80|160|320|auto
host/bin/w1700k occupancy --seconds 5    # DSP spectrum occupancy report beside the live stream
host/bin/w1700k start --channels 2       # coherent 2-channel RX (up to 2 × 160 Msps)
host/bin/w1700k stop                     # stop streaming cleanly
```

#### D. SoapySDR & GNU Radio (`driver=w1700k`)

```sh
# Build (and optionally install) the SoapySDR plugin:
uv run host/build.py soapy
export SOAPY_SDR_PLUGIN_PATH="$PWD/host/soapy/build"
export W1700K_CONTROLLER="$PWD/host/bin/w1700k serve"

# Verify discovery and benchmark throughput:
SoapySDRUtil --find="driver=w1700k"
SoapySDRUtil --probe="driver=w1700k"
SoapySDRUtil --args="driver=w1700k" --rate=160e6 --direction=RX

# Capture with GNU Radio (gr-soapy):
python3 host/soapy/examples/gnuradio_capture.py --freq 5250e6
```

- For a **read-only** SoapySDR client that attaches directly to a Hub-launched stream without SSH (`w1700k serve`), pass `driver=w1700k,controller=none,service=none`.
- In GNU Radio Companion, add a **Soapy Custom Source** with driver `w1700k`, output format `CS16` (native, fastest) or `CF32`, and sample rate `40e6`, `80e6`, `160e6`, or `320e6`.
