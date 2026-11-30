# W1700K SDR Build, Install & Wideband IQ Quickstart

A concise end-to-end guide for building the W1700K SDR system images, installing onto a stock Gemtek W1700K/W1700K2, pushing fast SSH updates, and reading wideband IQ streams on your host.

For full technical details, see [host-tools.md](host-tools.md) and [platform-and-firmware.md](platform-and-firmware.md).

---

## 1. Prerequisites

- **Hardware**
  - Gemtek W1700K (HW 1.x), W1700K2 (HW 2.1), or XR1710G
  - Ethernet cable from host to `lan3` (management port, `192.168.1.1`)
  - Ethernet cable from host to `wan` / `eth1` (10 GbE IQ export port, `10.77.0.1`)
  - 3.3 V USB-UART serial adapter (`115200 8N1`) — required only for the initial install, kernel updates, or NAND backup/restore
- **Host**
  - [`uv`](https://docs.astral.sh/uv/) (Python 3.10+) — runs `build.py` on **Linux, macOS, and Windows** (PEP 723 handles Python dependencies automatically)
  - OpenSSH key pair (`~/.ssh/id_ed25519.pub`, `id_ecdsa.pub`, or `id_rsa.pub`)
  - On native Linux: `gcc`, `g++`, `clang` (≥ 17), `lld`, `llvm-objcopy` (or `zig` / `ziglang`), `make`, `git`, `patch`, `perl`, `rsync`, `bc`, `cpio`, `unzip`, `xxd`, `openssl`, `squashfs-tools`, `libfftw3-dev`, `zlib1g-dev`, `libssl-dev`, GNU coreutils `install`, and optionally `libsoapysdr-dev` for SoapySDR / GNU Radio
  - On macOS/Windows (or anywhere with `--docker`): Docker or Podman (`build.py` automatically runs Linux-only targets inside `platform/docker/Dockerfile`)

---

## 2. Build Everything

From the repository root:

```sh
uv run build.py
```

- The first build downloads ~500 MB of SHA-256-pinned sources and compiles the Buildroot cross-toolchain (~10 minutes on a multi-core machine). Incremental builds take seconds.
- Limit parallelism with `--jobs N` (or `JOBS=N`).
- Useful targeted commands:

```sh
uv run build.py sdr rootfs images   # unit driver/clients + SquashFS rootfs + update bundle
uv run build.py firmware            # rebuild MT7996 RISC-V firmware set only
uv run build.py host                # rebuild host stream/spectrum/recv/SoapySDR tools only
uv run build.py check               # run full test suite -> tests/build/report.html
```

Built images are written to `platform/build/images/`:
- `w1700k-loader.itb` — U-Boot loader
- `w1700k-system.itb` — Linux kernel + device tree FIT
- `rootfs.squashfs` — read-only zstd SquashFS root filesystem
- `w1700k-update.tar` — signed-manifest update bundle for SSH flashing

---

## 3. Host Network Setup (Once)

Configure the management link (`lan3`), the 10 GbE export link (`eth1`), and UDP socket buffer headroom for high-rate wideband IQ:

```sh
# Management port (to unit's lan3 -> 192.168.1.1)
sudo init/host/link up IFACE_MGMT
sudo init/host/tftp-forward enable IFACE_MGMT   # redirects stock U-Boot UDP 69 -> 7071
                                                # (omit if using --stock-transport serial)

# 10 GbE export port (to unit's eth1 -> 10.77.0.1)
sudo init/host/link keep IFACE_10G 10.77.0.10/24 9216

# Recommended on Linux hosts for zero-drop 160–320 Msps UDP IQ capture:
sudo sysctl -w net.core.rmem_max=67108864
```

---

## 4. Install or Update the Device

### A. First-Time Install (from Stock Firmware — Serial + `lan3`)

`init/install` backs up the entire stock NAND and MT7996 calibration EEPROM to `~/.local/share/w1700k/units/<SERIAL>/`, embeds your SSH public key, flashes our U-Boot + Linux + rootfs into the first firmware slot, and leaves the second stock slot untouched:

```sh
init/install          # power the unit on when prompted (~5 minutes)
```

- Pass `--stock-transport serial` to skip `tftp-forward` / UDP 69.
- Pass `--backup-only` to take the NAND backup without writing anything.
- Verify SSH access once booted:

```sh
ssh root@192.168.1.1
```

### B. Subsequent Updates Over SSH (No Serial Needed)

```sh
uv run build.py sdr rootfs images
init/flash --ssh                                               # loader + rootfs in one reboot (~1 min)
init/flash --rootfs --ssh                                      # rootfs only
init/flash --bundle platform/build/images/w1700k-update.tar    # from an update archive
```

- Our U-Boot keeps `rootfs.old` beside `rootfs.new` in `/durable` and automatically rolls back to the previous rootfs if a new image fails to boot or is not confirmed.
- Use `init/flash --system` (over serial) when updating the Linux kernel FIT itself.

### C. Restoring Stock Firmware

```sh
init/restore
```

---

## 5. Launching & Reading the Wideband SDR Stream

The MT7996 streams up to **320 Msps** of 14-bit complex IQ across **2.4 GHz (band 0)**, **5 GHz (band 1)**, and **6 GHz (band 2)** over `eth1` UDP (`10.77.0.1` → `10.77.0.10:7700`).

### Step 1 — Start the Host Stream Receiver (`w1700k-stream`)

```sh
uv run build.py host
host/stream/build/w1700k-stream --bind 10.77.0.10 --port 7700 --report 2
```

- `--report 2` prints a JSON health line every 2 seconds (`slices`, `lost`, `socket_drops`, `overruns`, `reduced`).
- If you see `socket_drops`, increase the kernel receive buffer (`sudo sysctl -w net.core.rmem_max=67108864`).
- For a slower host or concurrent spectrum + recording at 320 Msps, enlarge the shared ring with `--ring-mib 1024`.

### Step 2 — Start the Receiver (`host/bin/w1700k` or `w1700k-spectrum`)

#### A. Live Spectrum & Waterfall Web UI (`w1700k-spectrum`)

```sh
PATH="$PWD/host/bin:$PATH" host/spectrum/build/w1700k-spectrum --controller "host/bin/w1700k serve" --listen 127.0.0.1:8073
# Open http://127.0.0.1:8073/ in your browser and press ▶
```

#### B. Live RF Tuning & Control from the Host CLI (`host/bin/w1700k`)

```sh
host/bin/w1700k load                       # loads firmware, brings up all 3 bands (~2 s)
host/bin/w1700k band 1 --rate 320 --lo 5250M
host/bin/w1700k start                      # starts UDP IQ export to 10.77.0.10:7700
host/bin/w1700k status                     # show band, LO, sample rate, packing, synth lock
host/bin/w1700k tune 5785M                 # retune LO mid-stream (~1 ms)
host/bin/w1700k gain --lna 2 --lpf 5       # or --agc
host/bin/w1700k filter 160                 # 20|40|80|160|320|auto
host/bin/w1700k occupancy --seconds 5      # DSP spectrum occupancy report beside the live stream
host/bin/w1700k start --channels 2         # coherent 2-channel RX (up to 2 × 160 Msps)
host/bin/w1700k stop                       # stop streaming cleanly
```

#### C. Record Raw IQ to Disk (`sdr-recv`) & Read in Python / NumPy

```sh
host/recv/build/sdr-recv --seconds 5 --out capture.ci16
```

Each `.ci16` file stores interleaved little-endian `int16` pairs `[I0, Q0, I1, Q1, ...]` on the 14-bit converter scale (`-8192 .. +8191`, full scale `8192`).

#### D. SoapySDR & GNU Radio (`driver=w1700k`)

```sh
uv run host/build.py soapy
export SOAPY_SDR_PLUGIN_PATH="$PWD/host/soapy/build"
export W1700K_CONTROLLER="$PWD/host/bin/w1700k serve"

SoapySDRUtil --find="driver=w1700k"
SoapySDRUtil --args="driver=w1700k" --rate=160e6 --direction=RX
python3 host/soapy/examples/gnuradio_capture.py --freq 5250e6
```
