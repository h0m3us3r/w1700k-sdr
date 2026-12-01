# Roadmap

## Where it stands

The receiver works end to end with only our firmware on the MT7996: up to
320 Msps of 14-bit IQ from any of the three bands, packed on the radio to fit
one 10 GbE link, received completely by the host, shown live in the browser.
Mid-stream controls tune the LO, set AGC or manual gain, set the analog filter
and switch bands. A load brings a power-cycled radio up in about 2 s; streams
start and stop without a reload. No MediaTek code is loaded, and the default
build (`uv run build.py`) is strictly receive-only. An opt-in `--with-tx` build
path adds the 3-band arbitrary-IQ TX service (`services/tx/`, disabled on boot
and defaulting to non-radiating on-die loopback; see [tx-sdr.md](tx-sdr.md)).

Around that: a stream fits the link the unit's port negotiates (160 Msps
lossless and 320 Msps at 14 bits per I/Q pair on 5 Gbit/s, fewer bits below
that); the front LED says what the unit is doing; an installed unit is
updated over ssh, root and loader, with every update undone unless confirmed
(or with `--no-rollback` on W25N04LV 256 KiB-block NAND units whose 28 MiB
`durable` UBIFS holds ~11.6 MiB free);
its login key is set, switched off and erased with the reset button, so a unit
can be handed over with no key on it; and a SoapySDR module gives the stream
to other programs. The serial console is still needed for a first
installation, the first loader and the kernel image.

## How the firmware became ours

1. **Our code on the MT7996.** The ROM does not authenticate the patch's hook
   table; a hook that makes the RAM-image CRC check pass lets our WM and WA
   load. A third hook counts the DSP as started, so none of MediaTek's DSP
   image is needed.
2. **Discovery.** A minimal WM of ours could replay register state captured
   from MediaTek's initialisation, and a radio warmed by MediaTek's firmware
   received; a power-cycled one received once the ROM patch's radio init and
   the A-die writes of MediaTek's load were replayed too. That showed what
   matters, and was not the product.
3. **Trace and decode.** MediaTek's firmware was traced on a power-cycled unit,
   every D-die register access (the WM core's own debug triggers) and every
   A-die SPI access (the ROM's SPI slots) in one ordered log with the code
   address of each, one calibration item at a time over 69 cold loads. Every
   procedure of the load was then regenerated record for record from
   MediaTek's code and tables, taking only read values and the EEPROM as
   inputs: the ROM patch's radio init, the common and per-band PHY init, the
   A-die RF init, every calibration item, the channel sets, and the capture
   set-up of the SPECTRUM command. Their registers and fields are in
   `include/hw/`.
4. **Reduce.** Measured on the bench against MediaTek's firmware: reception
   needs the RF init, the R-cal and RC calibrations and the synthesizer; the
   DC-offset calibration lowers the DC spur; the TTG IQ calibration's filters
   sit after the capture tap and do not touch the stream; every TX calibration,
   PHY table A, the 320 MHz background receiver and the channel set's MAC words
   can go. The MAC's receive path must be enabled (its transmit path stays
   off).
5. **Write it.** Each procedure was written in C for our WM from the headers,
   and checked access for access against the trace on the host before it ran
   on hardware. On a power-cycled unit the result leaves the radio as
   MediaTek's load does, register for register apart from measured
   calibration codes, and receives as well on every band.
6. **Commands.** Streams, band set-up, rate and RF control (tune, gain,
   filter, trim, band switch) are commands to our firmware, one per parameter,
   with no channel numbers; the host writes no radio
   register, and the vendor path (MediaTek's firmware, the replay, the
   SPECTRUM prime, the REG_ACCESS edit, the vendor download) is gone.

## Next

### A unit in someone else's hands

- **Updates for a unit installed elsewhere.** `init/flash --ssh` builds a
  unit's root on the host from the unit's directory there, which holds its ssh
  host key. A host that did not install the unit has no such directory, so it
  cannot update it. Either an "adopt" step makes the directory from the unit
  over ssh, or the host key moves out of the root, beside the paperclip key's
  slot, and one root fits every unit.
- **A signed update archive.** Every image is hashed before and after it is
  written, which guards against corruption and says nothing of who made it.
  A signature over the archive's manifest, checked by `init/flash --bundle`.
- **The kernel image over ssh.** It is a volume beside the root and could be
  staged and confirmed the same way; today it takes the console.
- **The first loader over ssh.** It is the one part a unit in the field can
  never have replaced. Two things would change that, and both have to be in
  place before a unit leaves, since stock's boot command and the first loader
  are written from the console:
  - Stock U-Boot carries on after a `bootm` that fails (measured: an image with
    a wrong hash, and erased flash, both return to the script, and `bootm
    damaged; bootm good` boots the good one). A boot command that tries
    `loader` and then `loader-b` would therefore survive a first loader torn by
    a power cut, and a confirmed second loader could then rewrite the first.
  - A watchdog armed by the first loader before it starts the second, so that
    one that hangs is reset without a hand on the plug.
- **The paths not yet run on a unit:** a console install with
  `--no-login-key`, and an RSA key handed over by the loader (both pass the
  tests and the loader's model).

### The low-power radio

Decided: the EFR32MG21 (Bluetooth LE, Zigbee, Thread) is held in reset by the
loader at every boot unless its owner's switch says on, and its serial port is
there only then; `w1700k-efr32 link` hands that port to a host over ssh
([platform-and-firmware.md](platform-and-firmware.md), [host-tools.md](host-tools.md)).
On the unit, the optional [Counter-Surveillance (`w1700k-sigwatch`)](services.md#4-counter-surveillance--sigwatch-servicessigwatch)
service uses the factory BGAPI 6.2.0 co-processor firmware for strictly passive
BLE advertisement scanning (zero `SCAN_REQ` / zero TX) when enabled. To take up later:

- **A fuller stack on the unit.** Beyond the lightweight BGAPI passive scanner,
  a standard Bluetooth host, a Thread border router, or a Zigbee coordinator on
  the unit needs other firmware in the radio and far more in the root (shared
  libraries, IPv6, a message bus); on the host they need only the link.
- **Other firmware in it**, which is what Thread, Zigbee or a standard
  Bluetooth controller would need. The factory image cannot be read back over
  the port, only through the debug header on the board: it is saved first.
- **Transmitting.** Anything that makes the radio advertise, scan actively or
  connect transmits at 2.4 GHz beside the unit's own 2.4 GHz antennas: its
  owner's decision each time, and the 2.4 GHz band's captures will show it.

### The GPS receiver

Decided: the receiver is off by default, switched off by the loader at every
boot unless its owner's switch says on, and its serial port is there only
then; `w1700k-gps link` hands that port to a host over ssh, where
`w1700k gps pty` makes it a device for gpsd, pygpsclient or any program that
reads a serial GPS ([platform-and-firmware.md](platform-and-firmware.md), [host-tools.md](host-tools.md)).
On the unit, `w1700k-gpsd` ([services.md](services.md#5-gnss--gps-viewer--waas-rtk--rf-jamming-servicesgps),
[ag3352.md](ag3352.md)) serves the live WAAS/RTK/L1-Jamming SPA (`:57019`), a
raw NMEA+RTCM3 TCP stream (`:57020`), and a local clean NMEA mirror
(`127.0.0.1:57021`) that all on-unit sniffers connect to automatically when
`w1700k-gpsd` holds `/dev/ttyS2` (otherwise sniffers read `/dev/ttyS2` directly).
To take up later:

- **The same for the samples.** Position and time handed to the host with the
  IQ stream, as the sniffer hands them over with its frames.
- **A finer clock.** The sniffer's clock is late by UART/NMEA latency and is
  stepped a quarter of a second at a time. Datasheet and PCB verification
  ([ag3352.md](ag3352.md#6-1pps-hardware-investigation-boot-pinmux--pcb-test-point-map))
  confirmed that AG3352Q `GPIO10` (Pin 18) is muxed active as 1PPS (`< 10 ns`
  1σ) in firmware, but is not routed out of the front RF shield to the AN7581
  (only 2-wire UART0 crosses to the host). Software calibration of UART NMEA
  delay—or an internal hardware bodge wire from Pin 18—would be needed to reach
  sub-10 ms or microsecond host sync.
- **What it is for besides.** Telling the units of a fleet apart and saying
  where each is.
- **What it is never for.** It is not a trust input: nothing a unit accepts
  is judged by GPS time, which anyone nearby can transmit. And where a unit
  is leaves the unit only by its owner's choice.

### The control plane

- **Unit-side control daemon.** The control plane is small (load, configure,
  start, stop, RF commands). A daemon on the unit can serve it on a socket, so
  the host no longer needs ssh for it, and a login key is for administration
  alone.
- **A dedicated command ring.** Commands use words in the firmware's mailbox
  page, relayed by the stream pump while it runs. A WFDMA command/event ring
  pair of its own (or the MT7996's second PCIe host interface) would give
  events and queueing. It would also let code be called on the WM during a
  stream, which the mailbox cannot do: the WM is inside the producer then.
- **Sample rate mid-stream.** A new sample rate is a RATE between streams; it
  could run inside a stream as a resumable program.

### Using the samples

- **Lower sample rates.** The stream and the SoapySDR module offer the
  radio's own rates, 40 Msps and up, which many SDR programs cannot take.
  Decimation in the stream service would serve them.
- **Calibrated levels.** dBFS to dBm per band and gain setting. The sniffer
  says a frame's level by its ratio to the receiver's noise meanwhile, and by
  a measured figure once there is one ([services.md](services.md#capture-format-gps--levels)).
- **Frequency coverage.** Measured LO coverage is 2.081–2.748 GHz and
  4.647–7.576 GHz (unit A; above 7.41 GHz by the lock flag only). Below and between needs external conversion, or capture of the
  2.4 GHz monitor receiver (chain 4 of band 0), whose own PLL is known but whose
  capture path is not.
- **Fewer datagrams.** At 320 Msps on 5 Gbit/s the host takes 127,000
  datagrams a second, and a single-queue adapter is where slices are lost.
  Two of the radio's chunks to a datagram would halve that.

### Processing on the chip

- **The DSP cores.** Three RISC-V cores, one per band. A memory-to-memory
  DMA path into a core's data memory was found by a contributor
  (`tools/dsp/`), and core 0 now uses it: beside a stream it takes the
  spectrum of a chunk now and then and keeps account of what is in the air
  ([platform-and-firmware.md](platform-and-firmware.md#5-mt7996-risc-v-firmware-firmware); `w1700k occupancy`). Cores 1 and 2
  run the same program and are asked nothing yet.
- **The other two radios at once.** A stream captures one band. A second
  capture engine can take a snapshot of another band into the SYSRAM window
  while the stream runs, and the DMA path reaches cores 1 and 2 from there:
  done by hand from the host on a unit, all three radios' spectra right and
  the stream whole. In the firmware it would give occupancy on all three
  bands at once.
- **What else the cores are for.** Not the stream itself: the path carries
  0.9 GB/s against the 1.28 of 320 Msps, and a core has four clock cycles a
  sample at 160 Msps. A share of the chunks, one way, is enough for a
  detector: a squelch or trigger for a capture, a faster level meter for
  the shift of the split packing.

### Understanding the radio

- **The tables as formulas.** SETUP still applies MediaTek's per-frequency-group
  and per-bandwidth-class tables (and a TUNE does not reload the group tables);
  each should become a computed function of the LO and the sample rate.
- **More of the radio understood.** Many A-die registers of the RF init tables
  have no known function yet; they carry offset names and MediaTek's values.

### Proving it

- **Long runs.** A 24-hour stream with the export validated. The longest so
  far is 9 h 23 min at 320 Msps on a 5 Gbit/s link, the samples not checked:
  1 slice in 3.6 million lost, every one of them a datagram the host's adapter
  missed ([host-tools.md](host-tools.md#5-gbe-usb-adapter-toolsr8152-rtl8159)).
- **Links not yet run.** The 2.5 and 1 Gbit/s rows of the link table are
  arithmetic; 10 Gbit/s was run into a second unit as the far end, not into a
  host.
- **The second loader's failures** have now happened on a unit and recovered
  as the loader's model said: one that hangs, one that never boots the system,
  and a `loader-b` damaged at rest in four ways, each repaired over ssh
  afterwards ([platform-and-firmware.md](platform-and-firmware.md#transactional-ota-updates-system-update)). Still only in the model: power
  lost while the first loader writes or removes `loader-b`. And a loader that
  hangs for good waits for someone to cut the power; nothing resets the unit.

## Release checklist

- [x] Only our firmware on the MT7996, bringing the radio up from cold by
      itself, controlled only through commands.
- [x] Our firmware reaches registers only by their header names.
- [ ] Every known register named in `include/hw/` (offset names stand in where
      the function is unknown).
- [x] A clean clone builds and passes its tests; its firmware is
      byte-identical to the development tree's (with the Makefiles the build then had).
- [ ] The same with `uv run build.py`, which replaced them: `firmware`, `host`,
      `sniffer` and `check` have been run with it (the firmware is byte-identical), here and in
      a container; the platform targets, `toolchain` to `images`, have not, and neither has
      the container image's own recipe (`platform/docker/Dockerfile`). The first build in
      that image, on a user's machine, got as far as the kernel's source and stopped on
      Debian 12's Python; its clang could not have built the firmware either. The scripts,
      the tests and the recipe were then held to that release's versions as far as they can
      be without the image ([platform-and-firmware.md](platform-and-firmware.md)); the image itself is still to be built
      through to `images`.
- [x] The 802.11 sniffer (`services/sniffer/`) run live on a unit (tri-band 2.4 GHz wideband IQ + 5/6 GHz HW MAC sweep).
- [x] A clock for the unit. The sniffers and `w1700k-gpsd` set UTC time and tag captures from the live AG3352Q receiver on hardware where kept on ([services.md](services.md#capture-format-gps--levels), [ag3352.md](ag3352.md)). A unit whose receiver is off still starts at epoch until its owner sets the date.
- [ ] The same on a fresh machine (only the development machine has built it).
- [x] Install and return to stock run on a second unit (a W1700K2).
- [x] Updates run on a second unit (a W1700K2 from the factory: installed,
      every stream mode, then `init/flash --ssh`).
- [ ] Recovery (`init/flash --recovery`) run on a second unit.
- [x] A W25N04LV unit (W1700K2, ID `ef 8b 23`, 256 KiB blocks / 4 KiB pages,
      163-block vendor pool) installed and OTA-updated on hardware. Because
      256 KiB LEB UBIFS overhead leaves ~11.6 MiB usable in `durable`, SSH
      rootfs updates currently require `--no-rollback` (fitting two full rootfs
      copies with automatic rollback on W25N04LV would require enlarging
      `durable` or reducing rootfs size below ~5.2 MiB).
