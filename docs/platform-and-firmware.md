# Platform, Firmware, Driver & Provisioning Reference

This document consolidates the technical internals of the W1700K/W1700K2/XR1710G platform build ([`platform/`](../platform/)), installation and OTA flashing ([`init/`](../init/)), Linux kernel driver ([`kernel/w1700k_sdr/`](../kernel/w1700k_sdr/)), MT7996 RISC-V firmware ([`firmware/`](../firmware/)), and hardware register map ([`include/hw/`](../include/hw/)).

---

## 1. Build System (`build.py`)

`uv run build.py` orchestrates all targets in dependency order with pinned SHA-256 upstream archives ([`platform/sources.json`](../platform/sources.json)). On macOS or Windows (or with `--docker`), Linux-only targets automatically run inside the Debian container defined by [`platform/docker/Dockerfile`](../platform/docker/Dockerfile) and copy built artifacts back into the checkout.

| Target | Script | Output |
| --- | --- | --- |
| `toolchain` | `platform/rootfs/build.py toolchain` | Buildroot musl cross-toolchain + host tools (`bison`, `flex`, `mtd-utils`) |
| `linux` | `platform/linux/build.py` | Linux 6.18 `Image` + `an7581-w1700k-sdr.dtb` |
| `sdr` | `platform/linux/sdr.py [--with-tx \| --without-tx]` | `w1700k_sdr.ko`, static `mt7996-*`/`w1700k-*` clients, RX unit services (`services/*/build/unit/`), plus `w1700k-txd` when `--with-tx` |
| `firmware` | `firmware/build.py` | `firmware/build/`: `w1700k_rom_patch.bin`, `w1700k_wm.bin`, `w1700k_dsp.bin`, `w1700k_wa.bin`, `firmware.json` |
| `rootfs` | `platform/rootfs/build.py image [--with-tx \| --without-tx]` | `rootfs.squashfs` (128 KiB block zstd; omits TX files & inittab line unless `--with-tx`) |
| `loader` | `platform/loader/build.py` | `w1700k-loader.itb` & `w1700k-loader-b.itb` |
| `images` | `platform/images.py` | `w1700k-system.itb`, `w1700k-recovery.itb`, `rootfs.squashfs`, `durable-*.ubifs`, `w1700k-update.tar` |
| `dumper` / `restorer` | `platform/{dumper,restorer}/build.py` | Write-free NAND dumper and stock restorer FIT images |
| `host` | `host/build.py` | `w1700k-stream`, `w1700k-spectrum`, `sdr-recv`, `libw1700kSupport.so` |
| `sniffer`, `elrs`, `esb`, `esb-video`, `droneid`, `hub`, `tx` | `services/*/build.py host` | Host binaries for offline replay, benchmarks, and testing (`tx` is built in `all` only with `--with-tx`) |
| `check` / `sweep` / `bench` | `tools/{check_hw_names,test_report,unit_sweep,host_bench}.py` | Full unit test suite (`tests/build/report.html`), live unit sweep, and host stream benchmark |

**Two build paths (`--without-tx` vs `--with-tx`):**
- `uv run build.py` (or `--without-tx`, the default) builds a strictly receive-only image: `platform/linux/sdr.py` skips `services/tx`, and `platform/rootfs/build.py` omits `usr/sbin/w1700k-txd`, `usr/sbin/w1700k-tx`, `etc/w1700k/tx.conf`, and the `::respawn:/usr/sbin/w1700k-tx run` line in `etc/inittab`.
- `uv run build.py --with-tx` (or `W1700K_TX=1`) builds and installs `services/tx` (embedded RV32 DSP TX firmware + WM helper + `w1700k-txd` + `w1700k-tx` + `tx.conf`; TX stays disabled on boot and defaults to non-radiating loopback). Both `--with-tx` and `--without-tx` forward automatically into the Docker/Podman build container, and `stage_overlay()` unlinks stale TX files from Buildroot's target tree whenever you switch back to `--without-tx`.

Build-time safety assertions reject dropped Kconfig options, mismatched DTS wiring/partitions, OpenWrt's `mtk_bmt` (which corrupts vendor tables), NAND write paths linked into `dumper`, `bmtdetach` in any writable stage, or oversized images.

---

## 2. SoC Platform (`platform/`)

### Boot Chain & Flash Partition Map

```text
stock U-Boot (vendor, untouched)
  -> our U-Boot (loader / loader-b)    reads board ID, GPS/EFR32/key switches, applies staged OTA updates
  -> Linux 6.18 (FIT in system/fit)    mounts read-only SquashFS (system/rootfs) under a RAM overlay
```

All custom partitions fit entirely inside stock's first 64 MiB slot; stock's second firmware slot (`tclinux_slave`) and stock UBI remain untouched and read-only in `stock`. Supports both **W25N04KV** (128 KiB blocks, 2 KiB pages, 250-block reserve) and **W25N04LV** (256 KiB blocks, 4 KiB pages, 163-block vendor pool — verified on W1700K2 hardware; note its 28 MiB `durable` UBIFS leaves ~11.6 MiB usable due to 256 KiB LEB overhead, so SSH OTA rootfs updates use `--no-rollback`):

| Partition | Offset | Size | Contents | Linux Access |
| --- | --- | --- | --- | --- |
| `bootloader` | `0x0000000` | 2 MiB | Vendor BL2/BL31 + stock U-Boot | Read-only |
| `uenv` | `0x0200000` | 2 MiB | Stock U-Boot saved env | Read-only |
| `calibration` | `0x0400000` | 2 MiB | Factory serial/identity + 16 KiB MT7996 EEPROM (`+0x5000`) | Read-only |
| `loader` | `0x0600000` | 256 KiB | Primary U-Boot FIT (written over serial only) | Read-only |
| `loader-b` | `0x0640000` | 768 KiB | Secondary U-Boot FIT (OTA-updatable over SSH) | Read-only |
| `system` | `0x0700000` | 35 MiB | UBI: `ubootenv`, `ubootenv2`, `fit`, `rootfs` | Attached read-only |
| `durable` | `0x2a00000` | 28 MiB | UBI/UBIFS for persistent keys, hardware switches, and staged OTA updates | Detached (`durable-open`) |
| `stock` | `0x4600000` | 376 MiB | Untouched stock `tclinux_slave` + stock UBI | Read-only |
| `reserved-bmt` | `0x1be00000` | 66 MiB | Vendor bad-block reserve pool | Read-only |

### Vendor Bad-Block Translation (`platform/bmt/`)

Shared identically between our U-Boot and Linux (`airoha_bmt*.c`):

```text
logical --[BBT shift]--> physical --[BMT substitution]--> final
```

- Restricts writes strictly to `system..durable` (generated from `platform/partitions.py`; `loader` also permits `loader-b`). Never touches `calibration`, `bootloader`, or `stock`.
- Replaces failing or non-erased blocks atomically using a fixed journal block: stages replacement data in a pool block, records intent, publishes the new BMT, and retires the old table. Interrupted replacements recover deterministically on the next boot; unreadable metadata falls back cleanly to `READ-ONLY` translation rather than failing boot or rewriting tables.

### Board Detection, PHYs & Peripherals

- **Unified Image (`platform/boards.py`):** Runs identically on W1700K, W1700K2, and Gemtek XR1710G ([boards/xr1710g.md](boards/xr1710g.md)). At boot, U-Boot reads `serial_number` from read-only `calibration` and passes `/chosen/w1700k,board` (`w1700k`, `xr1710g`, or `unknown`) to Linux.
- **10 GbE RTL8261 PHYs:** Kernel patch `0013` writes the full `rtl8261c.bin` patch cleanly on every link-up (surviving PHY resets); patch `0014` polls switch MDIO with `udelay()` instead of 4 ms ticks, cutting boot-to-SSH time from ~60 s to ~10.5 s and link-up to ~5–6 s (10G) or ~18 s (5G USB).
- **GPS & EFR32 Hardware Switches:** Both are forced off/held in reset by U-Boot on every boot (`GPIO 43` GPS power, `GPIO 24` EFR32 reset) with UARTs disabled in the DTB unless persistent switches (`gps/switch`, `efr32/switch` in `durable`) enable them. Kernel patch `0015` fixes baud-rate divisors on `/dev/ttyS1` (115200–460800) and `/dev/ttyS2` (921600). See [ble-zigbee-and-gps.md](ble-zigbee-and-gps.md).

### Transactional OTA Updates (`system-update`)

Linux never writes `system` directly:

- **Rootfs OTA (`init/flash.py --rootfs --ssh [--no-rollback]`):** `system-update stage` writes `rootfs.new`, `rootfs.old`, and atomic `request` (with SHA-256 digests) into `durable/update/`, requiring `2 × size + 1 MiB` free. On reboot, U-Boot verifies `rootfs.new` before erasing `system:rootfs`, writes and reads it back to confirm its SHA-256, and sets `update_tried` (one of only 5 variables permitted by `CONFIG_ENV_WRITEABLE_LIST`). Once Linux answers SSH and `verify-storage` passes, `system-update confirm` removes `request` and cleans up; any unconfirmed reboot automatically rolls back to `rootfs.old`. Passing `--no-rollback` (e.g. on **W25N04LV** 256 KiB-block NAND units where empty `durable` has ~11.6 MiB free) stages `rootfs.new` alone (`size + 1 MiB` free required) without keeping `rootfs.old`; U-Boot still performs the full pre-write and post-write SHA-256 checks, but recovery from a non-booting rootfs requires the serial console (`init/flash.py --rootfs`).
- **Dual-Loader OTA (`init/flash.py --loader --ssh`):** `loader` (slot A, never modified over SSH) verifies and writes `w1700k-loader-b.itb` into `loader-b` and chain-boots it. Unconfirmed or corrupted `loader-b` images are automatically erased or bypassed on reboot, so the unit always retains a working loader.

---

## 3. Installation, Updates & Paperclip Key (`init/`)

### First-Time Install & Backups

- **Cross-platform installer:** `uv run init/install.py` (works on Linux, macOS, and Windows; `--list-ports` lists serial adapters). On macOS/Windows it defaults to `--uart auto` and `--stock-transport serial` (Kermit `loadb` over UART — no UDP port 69 or root required). On Linux, either configure `sudo init/host/tftp-forward enable IFACE` or pass `--stock-transport serial`.
- **Steps:** Stops stock U-Boot -> boots write-free `dumper` -> backs up full 446 MiB ECC-corrected NAND (`~/.local/share/w1700k/units/<SERIAL>/nand.bin`) -> extracts 16 KiB `eeprom.bin` -> provisions per-unit `rootfs.squashfs` with your SSH key and unique host key (using native `mksquashfs` or Docker/Podman fallback) -> flashes `loader`, `system`, and `durable` -> updates stock `bootcmd` (preserving `bootcmd_orig`).
- **Per-unit overrides:** Placing `network.conf`, `sniffer.conf`, `esb.conf`, etc. inside `~/.local/share/w1700k/units/<SERIAL>/` automatically provisions them into `/etc/w1700k/` on install or `init/flash.py --rootfs`.
- **Raw NAND dump:** `init/rawdump` reads all 544 MiB (main + OOB, ECC off, untranslated) without writing anything.

### Updating, Migrating & Restoring

```sh
# Over SSH via eth1 (10.77.0.1) or lan3 (192.168.1.1) — no serial cable needed:
uv run init/flash.py --rootfs --ssh --device-ip 10.77.0.1
uv run init/flash.py --rootfs --ssh --no-rollback --device-ip 10.77.0.1  # W25N04LV (no rootfs.old copy)
uv run init/flash.py --ssh [--no-rollback]                               # loader + rootfs in one reboot
uv run init/flash.py --bundle platform/build/images/w1700k-update.tar [--no-rollback]

# Over serial console (required for kernel FIT, primary loader slot A, or durable wipe):
init/flash --system | --loader | --fit | --durable | --recovery

# Restore stock firmware from backup (rewrites only modified blocks via nandsync):
init/restore [--unit SERIAL] [--stock-slot]
```

Units installed before the 17 Nov 2026 flash layout change must migrate once over serial (`init/install --force` then `init/restore --stock-slot`); `init/flash` checks partition layouts before writing and refuses mismatches.

### The Paperclip Login Key (`init/key`)

The recessed reset button (`GPIO 0`, watched by `w1700k-key` and managed by `w1700k-keyslot`) controls a persistent SSH key slot (`key/slot` in `durable`) without needing a serial console. LED feedback is detailed in [led.md](led.md#the-reset-button):

- **Hold 5 s:** Toggle the slot key on (green rising) or off (red sinking).
- **Hold 10 s:** Open TCP port `7722` on `lan3` for 3 minutes (blue breathing) to accept a public key from `init/key [FILE.pub]`. Incoming keys are held (magenta double-flash) and only saved when confirmed by holding the button **3 s** (a tap or 1-minute timeout discards).
- **Hold 15 s:** Erase the slot key (red blinking hard).
- Pass `--no-login-key` to `init/install` or `init/flash` to build a rootfs with no baked-in key (relying solely on the paperclip slot).

---

## 4. Kernel Driver & Static Clients (`kernel/w1700k_sdr/`)

GPL-2.0-only driver (`w1700k_sdr.ko`, ABI in `include/uapi/w1700k_sdr.h`) binding MT7996 primary PCIe `14c3:7990`, disabling PCIe ASPM (required for 1.28 GB/s DMA), and running fully polled with no IRQs.

### `/dev/w1700k-sdr` Ioctls

| Ioctl | Role |
| --- | --- |
| `GET_INFO` | ABI version (`5`), capabilities, PCI ID, BAR0 size (`read()` also returns lock-free JSON status) |
| `ACQUIRE_HOST` | Take band-0 host ownership (`LPCR DRV_OWN`) |
| `DOWNLOAD` | Parse and download ROM patch or WM/WA/DSP RAM container via WFDMA TX16/TX17/RX0; allocates 1 GiB ring (131,072 × 8 KiB order-1 pages) on first call |
| `RESET_MT` | Pulse WiFi subsystem reset (`0x70028600` bit 0), release rings, unpin module |
| `READ_MEM` | Safe diagnostic reads restricted to host CSR (`0x000e0000`), ROM (`0x00800000`), and patch SRAM (`0x00900000`) |
| `STREAM_RX` | Run polled DMA stream pump on calling thread; supports zero-copy UDP export (`W1700K_SDR_EXPORT_SHORT` for split streams) |
| `STREAM_TX` | Send a userspace payload buffer (up to 64 KiB) to WM over `SDR_DMA_WM_TX` (WFDMA0 TX17) for high-speed DMA TX (`W1700K_SDR_CAP_STREAM_TX`) |
| `CTL` | Atomic word writes/reads (up to 64 each) in mailbox `0x0090b000..0x0090fffc`, serviced between sweeps during streaming with cached `L2_REMAP`/`L1_REMAP` across words |
| `LED` | Drive the 4 front-LED emitters (R, G, B, W, `0..255`) via hardware 250 Hz PWM generators |

### Static Unit Clients & Streaming Modes

Compiled statically against musl (`uv run platform/linux/sdr.py clients`) and installed in `/usr/sbin/`:

- `mt7996-probe`, `mt7996-download`, `mt7996-ctl` (`--serve` line-oriented JSON mode), `mt7996-stream`
- `w1700k-led` (50 FPS front status LED daemon), `w1700k-key`, `w1700k-gps-line`, `w1700k-efr32-line`, `w1700k-port-link`
- **Zero-copy export:** Sends 16-byte `SDR1` header + 8 KiB raw or 7 KiB packed slice per UDP datagram at line rate (requires AN7581 QDMA `TXQ_CNGST_DROP_EN` off).
- **NEON user-space senders (`mt7996-stream --send`):** 2 threads requantize raw slices on the SoC (`16/14/8/7` bits/sample pair under `SDR2`, up to 160 Msps or fragmented `--piece` datagrams).
- **Split 320 Msps on 5 GbE (`--split`):** Radio reduces 10/16 chunks (`3588 B`, exported zero-copy with `EXPORT_SHORT`) while 2 SoC senders reduce the other 6/16 (`SDR2`), with a third thread dynamically updating the radio's shift word (`0x0090f00c`).

### Driver Hazards

- Load `w1700k_sdr.ko` early at boot before RAM fragments (needs 1 GiB of order-1 pages).
- Always run `mt7996-download /dev/w1700k-sdr --reset` before `rmmod`.
- Never access WiFi power-island addresses (UMAC SYSRAM, PLE/PSE, LMAC) directly from the host; `READ_MEM`/`CTL` enforce safe windows to prevent SoC hangs.

---

## 5. MT7996 RISC-V Firmware (`firmware/`)

Built from scratch with Clang ≥ 17 (`rv32ima_zicsr` / `rv32imaf`), `ld.lld`, `llvm-objcopy`, and `openssl` (AES-128-CBC container sealing) — zero MediaTek binaries.

| Image | Role | Key Implementation Details |
| --- | --- | --- |
| `w1700k_rom_patch.bin` | ROM hooks (`rom_patch/`) | Only 3 instruction redirects: bypass `halWfdmaPdaCheckCRC`, repartition SYSRAM pool to 1 MiB ICAP (`0xe0400000..0xe04fffff`), and mark DSP started. Writes **no eFuses**. Verified against the pinned first-64 KiB ROM SHA-256 before download (`"unknown_rom": true` overrides for research). |
| `w1700k_wm.bin` | WM MCU (`wm/`, `radio/`, `stream/`) | 720 MHz Andes RISC-V. Runs `BRINGUP`, `SETUP`, `RATE`, `DCOC`, `CAPTURE`, `SELECT`, `STREAM` commands (receive-only by default: no TX cal, MAC TX disabled), resumable mid-stream RF control interpreter (`0x0090f400`), stream producer (`0x00930000`), and 28-bit/`reduce14` packers. With `firmware/build.py --with-tx` (`WM_WITH_TX=1`), also includes `tx_bridge.h` (`MCU_DMA0 RX0` → `MEM_DMA` → DSP DTCM ring bridge at `0x0090ff00`). |
| `w1700k_wa.bin` | WA MCU (`wa/`, `stream/`) | Co-packer (`pack.S`, `reduce14.S`) woken via soft-interrupt from WM; started lazily on first packed stream. |
| `w1700k_dsp.bin` | DSP cores (`dsp/`) | 640 MHz RV32IMAF occupancy analyzer on core 0 (32×64-pt Hann FFT averaged per 8 KiB chunk copied via MEM_DMA). With `firmware/build.py --with-tx` (`DSP_WITH_TX=1`), also compiles co-resident `dsp_tx.h` (`7.5 KiB` total ITCM, disjoint DTCM mailbox `0x0080..0x00ff`, `'TX01'` tag at `+0x14`). |

### WM Safety Guard & Hazards

- **Raw-op Guard (`stream/guard.h`):** WM boots locked and denies raw host ops targeting MAC TX/RX disables, TX blocks/FEM pins, eFuse controller, CONN semaphores, capture route grants, or wedging A-die registers (status `9`). On `--with-tx` firmware (`WM_WITH_TX=1`), writing `MT7996_PROBE_OWN_WM_LOOPBACK_MAGIC` (`'LPBK'`) enables a guarded loopback mode permitting exact `AW` of `ADIE_CHAIN_EN_LOOP` (`0x40fbfbcf`) while keeping external TX, FEM/ePA pins, eFuses, CONN semaphores, MAC `ARB_SCR`, and `HAZARD` ops strictly denied. `"raw_access": true` in host config unlocks for development.
- **CRAM Buffer Hazard:** ROM download packets write below `0xe0040000`; radio code loads strictly at `0xe0040000+`.
- **DSP Reset Hazard:** Touching DSP TCM while the DSP core is held in reset hangs the radio bus until power cycle.

---

## 6. Hardware Register Reference (`include/hw/`)

Plain-C, dependency-free register datasheet headers shared by firmware, kernel driver, and host tools:

- **Common:** `hw_bits.h` (`HW_BIT`, `HW_GENMASK`, `HW_GET`, `HW_PREP`).
- **MT7996 (`include/hw/mt7996/`):** `host.h`, `wfdma.h`, `conn.h`, `mac.h`, `secure.h`, `mcu_cmd.h`, `fw_format.h`, `mcu_map.h`, `mcu_irq.h`, `mcu_dic.h`, `mcu_periph.h`, `mcu_dma.h`, `rom_patch.h`, `probe_page.h`, `dsp.h`, `icap.h`, `cap_route.h`, `dfe.h`, `spectrum_cmd.h`, `capture_setup.h`, `iq_format.h`, `iq_reduce.h`, `phy.h`, `phy_map.h`, `phy_init.h`, `phy_chan.h`, `phy_cal.h`.
- **RF A-Dies (`include/hw/adie/`):** `adie.h`, `sx.h`, `rfmodes.h`, `mt7976.h` (2.4 GHz), `mt7977.h` (5/6 GHz), `rfinit.h`, `rfchan.h`, `sxchan.h`, `dcoc.h`, `adie_init.h`.
- **AN7581 SoC (`include/hw/an7581/`):** `memmap.h`, `scu.h`, `pcie.h`, `eth.h`, `npu.h`, `snfi.h`, `w1700k_board.h`, `xr1710g_board.h`.
- **Conventions:** `<CHIP>_<BLOCK>_<REG>` naming, confidence tags (`[measured]`, `[static]`, `[inferred]`), and `HAZARD:` warnings. `uv run tools/check_hw_names.py` enforces globally unique macro definitions across all headers.
