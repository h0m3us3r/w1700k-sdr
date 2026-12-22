# w1700k: host control

Python 3.10+ package that drives a W1700K over ssh: loading our MT7996 firmware, IQ streaming to
the host over 10 GbE, and live RF control. Every operation is a command to our firmware; the host
writes no radio register. Standard library only; the unit side is the `w1700k_sdr` driver and
its clients.

Run it from a checkout, with either entry point:

```sh
host/bin/w1700k status
PYTHONPATH=host python3 -m w1700k status
```

Build the firmware first (`make -C firmware`); the host reads `firmware/build/firmware.json`.

## Configuration

`~/.config/w1700k/config.json` (or `$W1700K_CONFIG`, or `--config`); every key is optional:

| key | default | meaning |
|---|---|---|
| `unit.host`, `unit.user`, `unit.ssh_key` | `192.168.1.1`, `root`, ssh default | ssh target |
| `unit.known_hosts` | ssh default | the unit's host key, e.g. the file `init/provision` wrote for it |
| `unit.bin_dir` | `/usr/sbin` | unit-side clients |
| `unit.module` | `/lib/modules/w1700k_sdr.ko` | driver loaded by `load` |
| `eeprom` | see below | the unit's calibration EEPROM |
| `firmware_dir` | `<repo>/firmware/build` | built firmware set |
| `export.interface`, `src_ip`, `dst_ip` | `eth1`, `10.77.0.1`, `10.77.0.10` | 10 GbE path |
| `export.dst_mac` | MAC of the local interface holding `dst_ip` | unset, the stream comes to this host, and a start is refused where that interface's MTU is below the stream's packets (`sudo init/host/link keep IFACE 10.77.0.10/24 9216`) |
| `export.port`, `export.ports` | `7700`, `8` | UDP destination port; source ports cycle over `ports` |
| `export.link_mbps` | the unit port's negotiated speed | what a stream may put on the link, Mbit/s, where that is less (a USB adapter that carries less than its Ethernet side links at) |
| `export.packing` | automatic | `raw`, `half`, `full`, `split`, `split16`, or `16`, `14`, `8`, `7` (bits per I/Q pair): every stream's packing set by hand, where the automatic choice is wrong for a link |
| `export.piece` | whole slices | bytes of a slice per datagram, 256..8192, for a path without jumbo frames (`1456` fits a 1500-byte MTU) |
| `export.second` | none | a second path, another port of the unit and another address of the host: `{"interface", "src_ip", "dst_ip"}`, and `dst_mac` and `link_mbps` as above; the port numbers are the first path's. A stream that the first link does not carry leaves by both ([Two ports](#two-ports)). Not with `export.piece` |
| `export.service` | `/w1700k-stream` | the shared memory of `w1700k-stream` on this host, which is told how many channels a stream has before it starts; `null` where the stream goes to another host |
| `mt7975` | `none` | how far a load brings up a W1701K's 2.4 GHz die, an MT7975: `on` brings band 0 up on it; `top` and `init` go part of the way and leave band 0 off (bench work). EXPERIMENTAL, and refused by a W1700K's bring-up ([Band 0 on a W1701K](#band-0-on-a-w1701k-its-mt7975)) |

All ssh traffic shares one ControlMaster connection (socket in `$XDG_RUNTIME_DIR`).

**Calibration EEPROM.** Each unit carries its own RF calibration, a 16 KiB EEPROM image
(7680 bytes used) in the factory `calibration` partition at NAND 0x405000. `init/install`
saves it from the unit's backup to `~/.local/share/w1700k/units/SERIAL/eeprom.bin`
(`init/eeprom --unit SERIAL` does it for an existing backup). The host loads the file the
`eeprom` setting names, else `~/.config/w1700k/eeprom.bin` if present. Without either it reads
the image from the unit it is talking to, out of that partition (which nothing of ours
writes), so a host with several units never gives one unit another's calibration. Only a unit
that gives none (a system without the partition) gets the saved copy, and only when exactly one
unit has one. The image is written into our WM's EEPROM buffer on every load, before the
bring-up; nothing is written to the unit's flash or eFuses.

Two units on one host have the same address and different ssh host keys. `init/install` writes
each unit's key to `~/.local/share/w1700k/units/SERIAL/known_hosts`; name the one in use as
`unit.known_hosts`, or keep both lines in `~/.ssh/known_hosts` (ssh accepts any of the keys it
holds for an address).

## Commands

| command | |
|---|---|
| `load [--band B]` | load our firmware, bring the radio up from cold, every band at its LO and sample rate; B captured (about 2 s) |
| `band B [--rate RATE] [--lo FREQ]` | capture band B; another rate (40, 80, 160, 320 Msps, or `640/2` on band 2) or LO |
| `start [--packing P] [--channels 2]` | start streaming (packing follows the rate and the link, see below; `--packing raw\|half\|full` sets this stream's by hand). `--channels 2`: two channels, see below |
| `stop` | stop streaming |
| `status [--rf]` | the state below; `--rf` reads the active band's synthesizer, filter and gain |
| `tune FREQ [--keep-phase \| --relock]` | LO of the active band, any Hz it locks at (`5250M`, `2.442G`, `2441.000123M`); the options: [Two channels](#two-channels) |
| `rephase [--chain N]` | start one chain's LO path again (channel 1 by default): its phase against the other chains lands anew in one of its two states; [Two channels](#two-channels) |
| `gain --agc` / `gain --lna 0..4 --lpf 0..9` | AGC or forced gain |
| `filter 20\|40\|80\|160\|320` | analog filter of the active band, at any sample rate |
| `trim 0..31` | filter RC trim |
| `occupancy [--seconds S] [--per-second N] [--threshold DB] [--keep]` | what is in the air around the LO, measured on the radio beside the running stream (below) |
| `serve` | the JSON control protocol below |
| `push [--from DIR] [--to DIR]` | development: copy a fresh driver and the clients to `/tmp/w1700k` |
| `fw` | development: our WM's and WA's status blocks (`wm.py`) |

After `push`, set `unit.bin_dir` to `/tmp/w1700k` and `unit.module` to
`/tmp/w1700k/w1700k_sdr.ko`; the next `load` replaces the running driver.

There are no channels. A band is three independent settings: its LO, its sample rate and its
analog filter. Defaults, all set by every load:

| band | radio | LO | sample rate | filter |
|---|---|---|---|---|
| 0 | 2.4 GHz, MT7976 (a W1701K's: an MT7975, [below](#band-0-on-a-w1701k-its-mt7975)) | 2442 MHz | 320 Msps | 320 MHz |
| 1 | 5 GHz, MT7977 | 5250 MHz | 320 Msps | 320 MHz |
| 2 | 6 GHz, MT7977 | 6105 MHz | 320 Msps | 320 MHz |

- **LO**: any Hz the band's synthesizer locks at; a load finds each band's span on the unit
  (`rf.lo_range_hz`; unit A: band 0 2080.7-2748.0 MHz, band 1 4646.6-7509.0, band 2
  4707.2-7576.2, 1 MHz kept inside the edges). The LO lands on the synthesizer's grid: steps of
  2.98 Hz on band 0, 11.92 Hz (below 5926 MHz) or 14.31 Hz on bands 1 and 2
  (`include/hw/adie/sx.h`); the state reports the LO realised.
- **Sample rate** 40, 80, 160 or 320 Msps on every band: the radio's 20/40/80/160 MHz bandwidth
  class (the code SETUP and RATE take), sampled at twice that. At 320 Msps the digital channel
  filter rolls off beyond about +-110 MHz, signal and noise alike (-9 dB at +130 MHz on band 2,
  where the SNR stays that of mid-band). **640/2** (band 2 only): the 320 MHz class, captured at
  640 Msps, every other sample streamed: 320 Msps flat to about +-155 MHz, but signals 160..320 MHz
  from the LO fold in at -2..-32 dB; the state reports it as `capture_rate` 640000000. The other
  bands have no 640 Msps datapath.
- **Packing** follows the rate and the link (the unit port's negotiated speed, read at each start,
  or `export.link_mbps` if lower); lossless where the link allows. `raw`: 14-bit IQ as
  captured, where it fits (160 Msps on 10 GbE, 80 on 5 Gbit/s, 40 on 2.5). `full`: every chunk
  packed to 28 bits (8 samples in 7 words) by the WM and the WA, 7/8 of the bytes, up to 160 Msps
  (160 on 5 Gbit/s, 80 on 2.5). `half`: every other chunk packed, which is all the two packers
  carry at 320 Msps (10 GbE). Where none of those fits, the unit's SoC requantises each chunk to
  fewer bits with a scale of its own and sends it itself (`mt7996-stream --send`): `16`, `14`, `8`
  or `7` bits per I/Q pair (8, 7 or 4 bits, or 11 levels, per component), the most that fit. That
  is not lossless: the quantisation noise lies about 53, 47, 28 and 25 dB below each chunk's
  peak. It carries 160 Msps on 2.5 Gbit/s (`14`), 80 Msps on 1 Gbit/s (`8`) and 40 Msps on
  1 Gbit/s (`16`), and stops at 160 Msps: reducing means reading every sample through the SoC's
  memory bus, which carries 1.0 GB/s beside the capture, and 320 Msps is 1.28 (measured: one core
  reads 0.60 GB/s, two 1.0, three 0.93; the zero-copy export of the lossless packings reads
  nothing). At 320 Msps the `split` packing shares the work instead: the radio's cores reduce
  10 of every 16 chunks to 14 bits (7 bits of I and of Q under a shift per chunk, which
  `mt7996-stream` sets from the levels its senders see, wide enough for twice the largest of the
  last second) and the driver exports those zero-copy, while the senders reduce the 6 raw chunks
  between: 4.6 Gbit/s, which a 5 Gbit/s link carries. It needs the module and the clients of
  this build (the export's `W1700K_SDR_EXPORT_SHORT`). **`split16`** is the same at 16 bits per
  I/Q pair: the radio's cores cut 11 of every 16 chunks to 8 bits of I and of Q, which costs them
  less than 7 bits do, so they take one more than in `split` and leave the SoC 5, which its senders
  reduce to `16`. That is 5.2 Gbit/s on the wire, more than 5 Gbit/s carries: it is never chosen
  by itself (`split` stays the choice at 320 Msps), and set by hand it is refused where the link,
  or the two paths of a stream by two ports, do not carry it (by two ports it follows `split`'s
  rules and has not been run). A stream may take 97.5 % of the link; a
  rate that no packing fits is refused with the rate the link would need. Set by hand
  (`export.packing`, `start --packing`, `serve --packing`), the packing is used whatever the
  link; only `full` and the numbered ones above 160 Msps, `split` and `split16` at or below it,
  and `split16` where the link does not carry it, are refused; the state reports it as
  `stream.packing_manual`.
- **Small datagrams** (`export.piece`): each chunk leaves as datagrams of at most that many of
  its bytes, through the unit's senders, whatever the packing: for a host interface or a path
  that carries no jumbo frames. Each datagram costs 82 bytes of the link and CPU on both ends;
  the senders are asked for at most 200 thousand a second (80 Msps packed or 160 Msps at `8` in
  1456-byte pieces), and the packing choice counts that in. Every rate from 80 to 239 thousand
  was clean with the packets counted at the unit's port, 200 and 239 thousand for two minutes
  each; but five runs in a row at 235 thousand once lost 0.1–0.2 % inside the unit for a reason
  not found, so the limit stays under that.
- **Filter** 20..320 MHz. It follows the sample rate by default (as wide as the rate, 320 MHz at
  640/2): it is the receiver's only anti-alias filter, and whatever it passes 320 MHz from the LO
  folds onto the band (18..20 dB down at 320 MHz, 32 at 160, 45 at 80, 65 at 40, 77 at 20, measured
  at 160 Msps on band 0). A filter set by hand (`filter MHZ`) stops them following, on every band,
  and is kept across LO and rate changes until `filter auto`; the state reports
  `rf.filter_follows_rate`.
  On band 0 the MT7976 has no 320 MHz filter code: 320 is its 160 MHz code widened (about -3 dB at
  +-100 MHz at 320 Msps on the die it was measured on, `include/hw/adie/mt7976.h`). It is widened
  by lowering the filter's trim, and at a low enough trim the widened filter oscillates: a line
  that wanders near +-145 MHz from the LO at about -20 dBFS, which the AGC takes for signal and
  answers with its lowest gain. The firmware keeps the trim out of those codes, so on a die that
  calibrates lower the 320 MHz filter is narrower rather than unstable.

## Behaviour

- A load downloads our firmware set (ROM patch, WM, WA), writes the EEPROM into our WM, and
  sends BRINGUP (the radio from cold: the patch's radio init, PHY init, RF init and calibrations
  on every die), then per band FILTER (its analog filter), SETUP (everything that follows from the
  LO and sample rate, the synthesizer, the DC-offset calibration at that filter) and CAPTURE
  (capture path, MAC receive enable), the captured band last; then each band's lock span is
  probed (TUNE bisection, then back to its LO) and SELECT points the capture at the band.
  About 2 s from a cold radio. A DC-offset calibration checks the codes it found against their
  range; what was out of range is a warning, once, and in the state (`rf.dcoc_out_of_range`:
  `[chain, "fine" | "coarse"]` of the captured band's last calibration). The band works all the
  same, with a larger offset on those chains: an MT7976 or MT7977 was given the item's default
  codes, the W1701K's MT7975 keeps what its engine left.
- The receiver state lives on the unit (`/tmp/w1700k-state.json`, cleared by a reboot), so CLI
  calls and `serve` sessions share it. Streams run detached on the unit; each is one STREAM
  command to our WM, acknowledged when it ends. Streams start and stop without a reload.
- Several controllers may drive one unit at once (the spectrum page's `serve`, a SoapySDR
  program's, a CLI call). Each reads the unit's state before every operation, and a `serve`
  session every two seconds while it has nothing to do: what another changed is adopted and
  reported as a state event, so a retune from one shows in the others within about two
  seconds, and an operation always acts on the receiver as it is. A long operation (load,
  configure, start, stop) is written to the unit before it begins: the other sessions report
  it as `busy`, wait for it before an operation of their own (up to two minutes, in case its
  session died), and do not take a stream it stops for one that ended by itself. A reboot of
  the unit is noticed the same way. Two operations sent at the same moment are not otherwise
  ordered: the later one to save its state wins.
- RF control (tune, gain, filter, trim, band switch) is one RF command each, which our WM
  expands and runs between stream chunks, or at once without a stream. A tune also rewrites the
  D-die words that follow the LO. Samples captured during a retune are invalid. The per-frequency
  calibration tables a SETUP applies (MediaTek's frequency groups) are not reloaded by a tune.
- `band`/`configure` to another band switches the capture source (ICAPCR8) with an RF command,
  also mid-stream; a new LO is a TUNE, also mid-stream. A new sample rate stops a running stream,
  runs RATE and CAPTURE (no synthesizer retune: the LO, gain and filter stay) and restarts it,
  packed as the new rate needs. A stream switched to a band whose rate its packing does not carry
  on the link restarts with the packing that does (raw to a 320 Msps band: half); otherwise it
  keeps running. A change the link cannot carry at all is refused and the stream stays as it was.
- After a load, a stream start and a band switch, every band's synthesizer lock is read
  (`radio.synth_locked`). A firmware reload does not reset the RF dies: a band whose
  synthesizer stays unlocked needs a power cycle of the unit, and is reported as an error.
- The export sends one 8 KiB slice per datagram: the unit's export interface needs a jumbo MTU
  (at least 8236; 9216 provisioned), checked before each start. So does the interface that
  receives it: where the stream comes to the host the controller runs on (no `export.dst_mac`),
  a start is refused if that interface's MTU is below the stream's largest packet, since an
  interface drops what is larger without a word (a USB adapter plugged in again is back at
  1500). `sudo init/host/link keep IFACE 10.77.0.10/24 9216` sets it for good.
- A stop compares what the stream's ports were handed with what they sent: the datagrams of the
  driver's export and of the unit's senders against each port's own frame count before and after.
  Where the ports sent fewer by more than 1 in 10,000 it says how many did not leave the unit and
  what each port sent. Nothing else counts these: a far end that holds a port back with pause
  frames makes the SoC's packet switch drop what the port cannot send, after the driver's queue,
  so the export sees nothing refused and the port's `tx_dropped` does not move [measured on a
  W1700K2, 2026-12-22: 320 Msps `half` by two ports into two USB adapters that together took 8.1
  of its 9.7 Gbit/s lost 16 % of its datagrams this way, and `split16` by `eth2` alone 0.03 %
  until kernel patch 0017 gave that port more of the packet switch: `platform/README.md`, "A far
  end that holds a port back"]. The ports' counts take in the control connection's frames, so
  the figure is at least what was lost.
- Nothing transmits: our firmware runs no transmit calibration and keeps the MAC's transmit
  path disabled.

## Band 0 on a W1701K: its MT7975

A W1701K's 2.4 GHz die is an MT7975, not the W1700K's MT7976. Without `mt7975` in the
configuration a load leaves it off, as it always has: band 0 is refused, and bands 1 and 2 work.
With `"mt7975": "on"` a load asks BRINGUP for the MT7975's bring-up up to stage on (its
argument, `wm.RADIO_MT7975`; [`firmware/README.md`](../../firmware/README.md), "Boards"), and band
0 comes up beside bands 1 and 2; `top` and `init` go part of the way and leave band 0 off, and
its refusal names the stage. A board without an MT7975 refuses any stage before anything is
written: on a W1700K or an XR1710G the load fails with "bringup: our firmware refused the MT7975
stage ...", and loads again once the key is out. EXPERIMENTAL.

With it on, band 0 is that die for every session (the state's `radio.mt7975` is `"on"`; it is
kept on the unit with the rest of the state):

- **LO** what it locks at on the unit, found at load as on the other bands (`rf.lo_range_hz`):
  2211.2..2736.9 MHz by the load's probe right after a power cycle on the one W1701K measured, and
  2211.0..2712.7 MHz on the same die warm (2026-11-28: the upper edge moves; a finer sweep of the
  die's words the day before put a clean lock at 2210.05..2733.98 MHz; MediaTek tunes it to
  2412..2484). Our
  firmware's TUNE takes 2150..2850 MHz on it, beyond those edges, so that another die's can be
  found. The LO lands on a grid of 30 MHz / 2^20 = 28.6 Hz (N.F = LO / 30 MHz in Q20, rounded half up); the
  state reports the LO realised, as on the other bands.
- **Sample rates** 40, 80, 160 and 320 Msps; no 640/2. Streams, band switches and gain (the AGC
  or forced) as on any band.
- **Lock.** LOCKS reads its done word (k 0 `0xd7c`; bit 21 is the flag MediaTek polls after
  every tune, and the only synthesizer indication its code reads) where it reads the other
  bands' synthesizer status, and its `0xd70`, which holds its VCO band code, where it reads their
  tuning voltage. The done flag was set at every LO tried, locked or not, so a lock is read from
  the words as the unit showed them about its edges (`include/hw/adie/mt7975.h`
  `MT7975_SX_D70_*`): the done flag set, `0xd70` [1:0] 0 (1 below the lock range, 2 above), the
  band code `0xd70` [22:13] off its rails 1023 and 0, and, after a tune, `0xd78` 0. A tune or a
  LOCKS that reads otherwise reports band 0 unlocked (`radio.synth_locked[0]`), saying which. `status --rf` reads its STATUS: the LO its frequency word gives (`lo_hz`), `vt`,
  `vco` done or not done, `done_word`, `vco_band_code`, every chain's filter row
  (`filter_codes`, 0..3, and `filter_mhz`) and `0xb00` field (`filter_b00`), and every chain's
  gain.
- **Filter.** Its analog filter is the words MediaTek's channel set writes by the bandwidth class
  (k 0..3 `0x160` [31:30], `0xb04` [7:6], `0xb00` [29:24], `0xe2c`, `0xe30`;
  `include/hw/adie/mt7975.h`, "The analog RX filter"). Its FILTER writes MediaTek's row of the
  width asked: 20, 40, 80 or 160 MHz, and 320 gives the 160 MHz row, its widest (so `filter 320`
  says so and the state's `rf.filter_mhz` is 160; at 320 Msps the spectrum server's roll-off
  correction, which is for a filter as wide as the sample rate, is then not offered). Its SETUP and
  RATE write the class's row again, so the controller sends its filter after each of them (not
  before SETUP, as on the other bands): the rate's while filters follow the rate (`filter auto`,
  the default: 40 MHz at 40 Msps, one class wider than MediaTek's, as on the other bands), else the
  one set by hand. On the unit (2026-11-27, a busy band, so rough) the rows widen in order, each
  wider than its class's channel: at 320 Msps the quiet floor's -6 dB points lay at -37.5..+32.5
  MHz for `filter 20`, -60..+60 for 40, -85..+65 for 80 and -115..+142.5 for 160 (and 320), so
  a 320 Msps stream of band 0 is about 260 MHz wide at -6 dB; the widths at each rate are in
  `include/hw/adie/mt7975.h`.
- **Trim.** `trim` writes its RC code on chains 0, 2 and 3, where its RC calibration writes it;
  chain 1, the bank that calibration measures on and whose code MediaTek never writes, keeps its own
  (its word is read and returned). Which way the code moves this die's corner is not established:
  on the unit (2026-11-27) the calibration gave 17, and at codes 11 to 23 chain 0's floor fell
  3 dB at +-45 to +-54 MHz under `filter 80`, the untrimmed chain 1's at +-40 to +-52 MHz in the
  same runs. No code made the filter oscillate.
- **Two channels.** `rephase` starts one chain's LO path again (the chain under software control
  as MediaTek's DC calibration takes it, receiving, off, handed back). It has no HOLD: its
  synthesizer does not follow its frequency words alone (on the unit, 2026-11-27, a move of 1 MHz
  that way left the LO where it was), and MediaTek's code always locks it again. So `tune
  --keep-phase` is refused for it, and a tune under two channels locks it again and says that the
  phase between its channels may have turned half a turn.
- **DC offset.** The controller sends band 0's SETUP without its DC-offset calibration, then its
  filter, then the calibration (the DCOC command), so the offset is measured at the filter the band
  then has. On the unit (2026-11-27) it took 10.5 ms and lowered the DC line (the mean of I and Q
  over 20,000 slices at 2437 MHz, 40 Msps) from -30.8 dBFS to -38 .. -44 dBFS, level with bands 1
  and 2 (-28.0 and -37.8 dBFS). Its codes stay in the die until a power cycle (a reload and its RF
  init keep them), so a warm die is not uncalibrated without it. A filter or trim set by hand
  later, or a RATE, is not followed by a new calibration.
- **`make sweep`** runs band 0's modes on a W1701K only with the key on and band 0 up; otherwise
  they are left out, and it says why. Every band-0 mode then gets its filter after its RATE.

The firmware's part has run on a unit [measured, 2026-11-26, one W1701K, by a development script
that set the controller's state by hand and left its lock check out]: stage on brought band 0
up; SETUP at 2437 MHz in the 20 MHz class; TUNE at 2400..2500 MHz, the done flag set every time
and the LO within 11 Hz; CAPTURE; and a 40 Msps raw stream at 2437 MHz arrived whole, with a
Wi-Fi channel 6 in it. On 2026-11-27 [measured, the same unit] the host's own load with the key
brought band 0 up with its SETUP, filter, DC-offset calibration and CAPTURE, and `make sweep` ran
38 of 38 modes with no slice lost (23 of them at 2.4 GHz: every rate, the hand-set packings, two
channels); FILTER read back every row, STATUS every word but the gain word under the AGC (now read
as the AGC), REPHASE gave its two states, TRIM wrote and read back its codes (which way they move
the corner is not established, above), HOLD did not move the LO (it is refused now), and the lock
edges were found by the words above. On 2026-11-28 [measured, the same unit, this firmware]: the
load probed band 0's lock span itself (2211.0..2712.7 MHz) and reported the three synthesizers
locked by the words; STATUS passed every check (the done word's [4:0] is live: 0..7 over ten
reads); a load without the key, after a session with band 0 captured, loaded bands 1 and 2 with its
warning and captured band 1; a load with the key again brought band 0 back; and the load ran on a
power-cycled unit (6.2 s, every band up and locked, no warning, band 0 streaming after it). Not yet run on a
unit: a DCOC whose codes are out of range (the firmware's range check reported nothing out of
range on any band after that load; the warning the host makes of one is tested on the host against
the simulated unit, `tests/host_fake.py`).

## Two ports

With `export.second` the unit may send a stream by two of its ports at once, to two addresses
of the host (two adapters, each in a network of its own):

```json
"export": {"interface": "eth1", "src_ip": "10.41.0.1", "dst_ip": "10.41.0.10",
           "second": {"interface": "eth2", "src_ip": "10.77.0.1", "dst_ip": "10.77.0.10"}}
```

- **Which streams.** Every one: with a second path a stream leaves by both ports. One that
  either link carries alone is then whole when either cable goes (`stream.needs` in the state
  is 1: it needs one of its two ports); one that neither carries alone takes both (`needs` 2),
  and its packing is chosen for what the two carry together: the driver's zero-copy export (`raw`, `half`, `full`, and the radio's chunks of
  `split`) shares the stream by the two links, each given 97 % of its own (the less of its port's
  speed and its `link_mbps`), so the two links' sum; the unit's senders (`16`, `14`, `8`, `7`, the
  rest of `split`) take the two paths in turn, half each, so twice the lesser link, and only
  where the second's `dst_ip` is in the /24 of its `src_ip` (they go by the unit's routing
  table; the controller gives the port that address for the stream where it lacks it). A
  `split` stream has both on each link, and nothing holds the senders back, so its export is
  told of each link only what the senders leave of the 97.5 % a stream may take (`--link` in
  the pump's command line: 1627 on a 2.5 GbE link at 320 Msps). By that
  count two 10 GbE links carry 320 Msps raw; two 5 Gbit/s ones 160 Msps raw; two 2.5 GbE ones
  (a W1701K) 160 Msps `full`, 80 Msps raw and 320 Msps `split`; two 1 Gbit/s ones 80 Msps at
  16 bits [computed; of these only the 5 Gbit/s row has run, below].
  `stream.interfaces` in the state names the ports a running stream leaves by, `stream.needs`
  how many of them it needs, `stream.second_mbps` the second's link as last read.
- **Before such a start** the second port must be up, with the MTU the packing needs, and so
  must its far end where that is this host; the unit's `mt7996-stream` must say what the driver
  can do (`--info`) and, for the driver's export, that it exports by two ports
  (`W1700K_SDR_CAP_EXPORT_PLAN`). Where any of that is missing the stream starts by the first
  path alone, packed for that one, and the reason is logged.
- **The cables.** The driver's export is addressed by MAC, port by port: sent by the wrong port
  it arrives nowhere, with nothing said. So before a start that exports by two ports each port
  is asked who is at its far end (`arping -D` from the unit, which needs no address on the
  port), and where the two cables are the other way round each path takes the other's port,
  keeping its addresses and its `link_mbps`, and the log says so. A port that reaches neither
  address's adapter is logged. The unit's senders go through its network stack, by its routing
  table: each path's far end is given a host route by the port it is cabled to, so they follow
  too. A stream by one path (no second, or a second that cannot be used) is asked the same of
  its port, and leaves by the unit's other stream port where its far end is there instead.
- **A cable pulled** while such a stream runs: the driver passes that port over until its link
  is back, the other carries its share, and what neither carries is lost (`export_unsent`); the
  stream does not end by itself. The status LED says which it is (`docs/led.md`): yellow over
  the stream's look where it is whole without its spare, red breathing where it is short.
- **Measured** on a W1700K, each 10 GbE port to a USB adapter linked at 5 Gbit/s, both behind
  one hub, `link_mbps` 4500 on each path:
  - 160 Msps raw (5.17 Gbit/s) by both: every slice of 20 s, 837,513 datagrams by each port;
    320 Msps `split` by both: every slice of 60 s; `make sweep`: 40 of 40 modes.
  - The cables the other way round: said, and 160 Msps raw arrived whole (30 s).
  - 80 Msps raw (2.59 Gbit/s, either link carries it) with each port taken down for 10 s in
    turn on the unit: no slice lost in 100 s. With a cable pulled by hand: about a second of
    that port's share lost at the pull (18,000 to 26,000 slices), then none on one link for as
    long as it stayed out (76 s); the unit reads a port's link once a second.
  - 160 Msps raw with one cable out: about 135 Msps arrives (the one link's 4.37 Gbit/s), and
    all of it again when the cable is back.
  - 320 Msps `half` (9.70 Gbit/s) does not run on these links: it sent for 15 ms and stalled.
    The two adapters share the hub's one USB link, and with no `link_mbps` the choice by the
    links' speed alone would pick that packing: **set `link_mbps` for USB adapters**.
  - Not run on a unit: a stream by one path finding its cable on the other port, and the
    senders' host routes with the cables the other way round (both are in the tests).
- **On the host**, `w1700k-stream --bind 0.0.0.0` takes both (and `--unit` once per unit
  address, to hear nobody else); each adapter needs its address and a jumbo MTU
  (`sudo init/host/link keep IFACE ADDRESS/24 9216` for each), and the unit's settings may give
  the second port its MTU at boot (`EXPORT2_IF`, `init/README.md`).

None of this has been run on a unit yet: what each path really carries, and what happens when a
USB adapter overruns or a cable is pulled, is still to be measured.

## Occupancy

`w1700k occupancy` says what is in the air around the active band's LO while a stream runs: for
each 64th of the sample rate, how strong it was and in what share of the time something was
there. The radio works it out itself: one of the MT7996's DSP cores is handed a chunk of the
stream now and then and keeps the account ([`firmware/README.md`](../../firmware/README.md),
"Occupancy"). The stream goes on untouched, and no consumer on the host is needed.

```sh
w1700k band 1 --rate 160 --lo 5180M && w1700k start
w1700k occupancy --seconds 2
```

On a unit, in a quiet hour (the `hz` values are the LO the synthesizer's grid gives):

```json
{"report": 13, "snapshots": 200, "snapshots_since_on": 200, "bin_hz": 2500000.0, "peak_dbfs": 0.0, "gain_span_db": 34.2, "learned_from": 37, "dsp_ms": 0.373,
 "bins": [{"hz": 5099999995, "in_band": false, "mean_dbfs": -80.5, "max_dbfs": -63.1, "noise_dbfs": -87.4, "busy": 0.145, "strong": 0.005},
          ...
          {"hz": 5174999995, "in_band": true, "mean_dbfs": -28.9, "max_dbfs": -16.8, "noise_dbfs": -35.3, "busy": 0.21, "strong": 0.21},
          ...],
 "wifi": [{"channel": 36, "mhz": 5180, "busy": 0.21, "strong": 0.21, "max_dbfs": -16.8},
          {"channel": 40, "mhz": 5200, "busy": 0.14, "strong": 0.12, "max_dbfs": -22.3}]}
```

| option | default | |
|---|---|---|
| `--seconds S` | 1 | how long the report covers |
| `--per-second N` | 100 | snapshots a second, about; beside a 160 Msps stream the radio gets to about 68, beside 320 Msps to about 40, and the report then takes that much longer |
| `--threshold DB` | 6 | a bin is busy when it is this far above its noise in that snapshot |
| `--keep` | | leave it running; the next `occupancy` then answers with the next report |

How to read it:

- A snapshot is one 8 KiB chunk of the stream, 2048 samples: 51 us at 40 Msps, 6.4 us at
  320 Msps. `busy` is the share of the snapshots in which the bin was above the threshold, so it
  is a share of the time for anything longer than a snapshot.
- `busy` is energy, and near a strong transmitter its skirts make bins all over the span busy
  while it sends. `strong` is the share in which the bin was busy and within 20 dB of the
  strongest busy bin of that snapshot: where transmissions sit. `wifi` gives both for each 20 MHz
  Wi-Fi channel, as its busiest bin has them.
- Levels are dBFS (0: a tone that fills the converter) and as sampled. With the AGC on, the
  receiver's gain moves with what is in the air (`gain_span_db`: how far the noise moved over the
  report), so a level is not a field strength; `busy` and `strong` do not depend on the gain.
  With a fixed gain (`w1700k gain --lna .. --lpf ..`) levels compare across snapshots.
- The samples come at twice the channel filter's width, so only the middle half of the bins is
  inside the filter (`in_band`); the outer ones show the filter's skirts, and at low gain their
  noise is under the converter's last bit, so little there means anything. `wifi` lists the
  channels that lie inside the filter whole: at 160 Msps that is an 80 MHz span.
- The noise is found by the radio, not set: `noise_dbfs` is what it took each bin's noise to be.
  Its shape over the bins is what the quiet moments share: the radio keeps the first 64
  snapshots after being turned on (they are in the first report, which therefore takes that long
  at the least) and takes the shape from the largest group among them that are alike but for the
  gain: `learned_from` of the 64. Under 8, the band was hardly ever quiet over this span: the
  report says so in `note`, its shares are not to be trusted, and with `--keep` the radio goes on
  looking, 64 snapshots at a time. Seen at 2.4 GHz in a flat with many networks: 30 of 64 quiet
  over 40 MHz, 3 to 6 over 160 MHz; a narrower span sees more quiet.
- What it cannot see: a signal that fills more than seven eighths of the span reads weaker than
  it is, and what is there all the time, the same, is noise to it.
- A firmware set built before the DSP image existed has none: the command then says so, and
  nothing is touched. `make -C firmware`, then `w1700k load`.
- A stream of two channels is refused: its chunks hold two chains' samples in turn, and the
  radio reads a chunk as one chain's.

Measured on a unit: the stream lost no slice with it on at 40, 160 and 320 Msps; its shares
agreed within 0.04 in every bin (0.02 on average) with the same rule worked out on the host from
every chunk of the same six seconds; and on 6 GHz with nothing in the air no bin was busy.

## Two channels

`start --channels 2` streams two receive chains of the band together: chains 0 and 1, the radio's
two capture paths, sampled at the same instants, each at the band's sample rate.

- **What it costs.** Two channels at a rate are to the radio, the unit and the link what one
  channel is at twice that rate, and the packing is chosen so: 2 x 40 Msps goes raw where 80 Msps
  does, 2 x 160 Msps is packed as 320 Msps is. Two channels are streamed up to 160 Msps each;
  320 Msps each and `640/2` are refused.
- **Which chains.** Chains 0 and 1, on every band. The capture gives no choice of others on this
  datapath: for other antennas, their cables are moved.
- **Gain.** Under the AGC each chain's gain steps by itself, and with it the ratio and the phase
  between the channels. A two-channel stream therefore fixes one gain on both chains (LNA 2,
  LPF 5) unless one was set by hand, says so, and a `stop` gives the AGC back.
- **While it runs** the LO may be tuned and the gain and filter set. Another sample rate or band
  stops the stream, makes the change and starts it again as two channels, packed for what they
  then cost; a rate or band two channels cannot have (above 160 Msps each) is refused before
  anything is stopped, and the stream runs on.
- **The readers.** `w1700k-stream` on this host is told first (`export.service`) and lays every
  slot out by channel ([`../stream`](../stream/README.md#two-channels)); the state says
  `stream.channels`. The channels are sample-aligned (measured on all three bands: no
  whole-sample offset); a gain, a few nanoseconds of delay and a phase between them remain, from
  the antennas, the filters and the synthesizer, and are not calibrated out here.
- **Measuring them.** [`tools/two_channel.py`](../../tools/two_channel.py) `measure` or `watch`
  gives channel 1 against channel 0 (gain, phase at the LO, delay) from any signal that reaches
  both chains, and says how much of the spectrum it went by. From one source split by cable
  into both connectors that is the unit's own; from an antenna it includes the air.
- **What holds still** (one unit, a transmitter that did not move, so that changes are the
  unit's): the gain to a few tenths of a dB, and everything through stream restarts, changes of
  rate and a change of band and back. The phase does not survive a new lock of the
  synthesizer: on every radio a retune that locks it again, even of 1 MHz and back, leaves the
  phase in one of two states half a turn (180 degrees) apart, at random (about half and half of
  10 to 30 such retunes, at 2390, 5200 to 5880 and 5900 to 5985 MHz), and within a state it
  comes back to a few degrees. A firmware load can change it too.
- **Retuning with the phase kept.** While a two-channel stream runs, `tune` moves the LO by the
  synthesizer's frequency words alone and leaves its lock as it is, wherever that reaches: 16
  MHz either side of where the band last locked (12 MHz at 2.4 GHz), and not across 5926 MHz,
  where the synthesizer changes its ratio. Measured through the controller on all three radios
  (14 moves each over the whole reach and back): the phase between the channels stayed within
  6 degrees at 5250 and 5530 MHz, 1 degree at 5960 MHz and 2 degrees at 2390 MHz, never half a
  turn, while ten new locks at the same LO flipped it about every other time. A second unit did
  the same at 5250, 5960, 6105, 6400, 6600, 6900 and 2442 MHz, and its lock ranges and the tuning voltage a move uses
  are the first's to within a step. The call returns
  when the loop has settled (at once up to 8 MHz, 30 ms after 16 MHz).
- **When it locks again.** A target beyond the reach is still tuned to: the synthesizer locks
  again there, a warning says so, and the reach is around the new LO from then on. So does a
  move whose loop did not settle (the tuning voltage is checked after every one). The state
  counts each band's locks in `rf.relocks`: a phase measured under one count holds under that
  count, to the half turn. `tune --keep-phase` (`"phase":"keep"`) asks for the lock to be kept
  with or without a stream, and is refused where it cannot be; `tune --relock`
  (`"phase":"relock"`) locks again. A stream of one channel locks again on every tune, as it
  always did: that centres the loop at each LO, and it has no second channel to keep a phase
  with.
- **Which of the two states.** Nothing found in the radio says it: not the chains' DC offsets,
  not a status bit of the synthesizer, not its test-tone generator (which reaches the chains
  only as a second-harmonic line that half a turn leaves as it was). What does is the noise:
  with no signal at all, part of each chain's floor is common to both (a correlation of 0.02 to
  0.4 by frequency on 5 and 6 GHz, 0.4 to 0.7 at 2.4 GHz, at LNA 2), and the phase of that
  common part takes two values half a turn apart that follow the state.
- **Where the half turn lives.** In each chain, not only in the synthesizer: switching one
  chain's blocks off and on leaves the state changed about every other time on one unit's
  three radios, and on a second unit every other time at 2.4 GHz but one time in five on its
  5 and 6 GHz radios. `w1700k rephase` does that to channel 1 and nothing else (no new lock;
  counted in `rf.relocks`): a cheap way to throw the dice again.
- **The same state every time.** [`tools/two_channel.py`](../../tools/two_channel.py) `align`
  puts the two together. The first time at an LO it learns the state it finds as that LO's
  reference (`~/.config/w1700k/phase-reference.json`); every later time it reads the state and
  rephases channel 1 until it is the reference's again, so a phase measured between the
  channels at that LO holds after any retune, reload or restart once `align` has run. `align
  --follow` stays and does it after every retune it sees; `state` only reads. Checked against a
  carrier's reading after a new lock and `align`: the reference state 16 of 16 times at 2442
  MHz (a busy Wi-Fi channel) and at 2391 MHz, 14 of 14 at 5340, 5700 and 5960 MHz, 50 of 50 at
  5220 MHz; on a second unit 14 of 14 at 2391, 2442, 5700 and 5960 MHz and 12 of 12 at 5340
  MHz, and 14 of 14 at 6105, 6300, 6500, 6700, 6900 and 7100 MHz. Not trusted in a channel an
  access point fills (5180 MHz there: the reading goes by its signal, and
  says the channel is busy). A reading takes 0.05 s of quiet stream (bursts are left out, so about a second by
  the clock in a busy channel) and an align two or three of them. Where too little noise is
  shared, or the reference no longer fits, it says so and changes nothing. The reference is the
  noise's phase at this unit's antennas where it stands: what the unit shares is picked up from
  its surroundings, so a unit moved, or re-cabled, may need its references learned again
  (`align --learn`); how long one holds otherwise has not been measured beyond an afternoon.

## The low-power radio

The W1700K carries a second radio, a Silicon Labs EFR32MG21 for Bluetooth LE
and Zigbee/Thread, which the unit holds in reset unless its owner turns it on
([`platform`](../../platform/README.md#the-low-power-radio); a guide to it and
the GPS receiver: [docs/ble-zigbee-and-gps.md](../../docs/ble-zigbee-and-gps.md)). `w1700k efr32`
is that radio from the host. It involves no receiver state and starts no
controller.

| | |
|---|---|
| `efr32 status` | whether it runs (`efr32`), what start-up does (`start`), whether its port is there (`port`) |
| `efr32 on [--keep]`, `efr32 off [--keep]` | let it run or hold it in reset, until the unit next starts; with `--keep`, at every start-up too |
| `efr32 identify` | ask the radio what firmware it runs |
| `efr32 pty [--baud N] [--name PATH]` | its serial port as a terminal device on this host, until stopped |

The port is there only at a boot where the radio is kept on, so the first time
is `w1700k efr32 on --keep`, a restart of the unit, then `identify`:

```
$ host/bin/w1700k efr32 identify
{"firmware": "bgapi", "stack": "6.2.0", "build": 212, ...}
```

- **`identify`** sends the two commands of Silicon Labs' BGAPI that every
  Bluetooth co-processor image answers and that make it do nothing else
  (`system_hello`, `system_get_version`). The factory firmware is such an
  image. Other firmware will not answer, and that is said.
- **`pty`** prints a device path (`/dev/pts/N`) and stays: that device is the
  radio's port, at 115200 baud (the factory firmware's), 230400 or 460800, 8N1
  without flow control, carried over ssh. Point a Bluetooth host stack, a
  flasher or a terminal at it. The link adds a few milliseconds each way.
  With `--name PATH` it makes a link to the device at that path for as long as
  it runs and prints that instead: a name that stays the same from run to run.
- **What goes through the port is the user's doing.** A host that tells the
  radio to advertise, scan or connect makes the unit transmit at 2.4 GHz, up to
  10 dBm, beside its own 2.4 GHz antennas. Nothing here does that.

## The GPS receiver

The W1700K carries a GPS receiver (an Airoha AG3352), which the unit keeps
switched off unless its owner turns it on
([`platform`](../../platform/README.md#the-gps-receiver)). `w1700k gps` is
that receiver from the host. It involves no receiver state of ours and starts
no controller.

| | |
|---|---|
| `gps status` | whether it runs (`gps`), what start-up does (`start`), whether its port is there (`port`) |
| `gps on [--keep]`, `gps off [--keep]` | switch it on or off, until the unit next starts; with `--keep`, at every start-up too |
| `gps check [--seconds N]` | listen: does it talk, and has it a fix |
| `gps pty [--baud N] [--name PATH]` | its serial port as a terminal device on this host, until stopped |

The port is there only at a boot where the receiver is kept on, so the first
time is `w1700k gps on --keep`, a restart of the unit, then `check`:

```
$ host/bin/w1700k gps check
{"sentences": {"GGA": 3, "GSA": 12, "GSV": 16, "RMC": 3, ...}, "bad": 0, "fix": "3d", "satellites": 7}
```

- **`check`** reads what the receiver sends for a few seconds and says what
  kinds of sentence came, how many lines were not sentences, whether there is
  a fix and from how many satellites. It never says where: the position is
  not looked at. It writes nothing to the receiver.
- **`pty`** prints a device path and stays: that device is the receiver's
  port, NMEA 0183 at 921600 baud, carried over ssh, and what is written to it
  goes to the receiver. Any program that reads a serial GPS opens it as one.
  With `--name PATH` the device has a name that stays:

  ```
  $ host/bin/w1700k gps pty --name ~/w1700k-gps &
  $ gpsd -N -n ~/w1700k-gps           # or: pygpsclient, with ~/w1700k-gps as its user-defined port
  ```

  Seen with PyGPSClient, the name as its user-defined port at 921600: a 3D
  fix and every sentence parsed. gpsd has not been run against it.
- **Where the unit is, is its owner's to know.** Nothing in this package or on
  the unit stores or uses what the receiver says; it goes where the owner's
  programs take it.

## `w1700k serve`

One JSON object per line on stdin; one reply per request `{"id":N,"ok":true,"state":STATE}` or
`{"id":N,"ok":false,"error":"..."}`; events without `id` in between. `status` is answered
immediately; other requests run one at a time in order.

| request | |
|---|---|
| `{"id":1,"op":"status"}` | |
| `{"id":2,"op":"load","band":1}` | `band` optional |
| `{"id":3,"op":"configure","band":2,"sample_rate":320000000,"capture_rate":640000000,"lo_hz":6105000000}` | `sample_rate`, `capture_rate` (default: the sample rate; 640000000 with 320000000 is 640/2 on band 2), `lo_hz` optional; restarts a running stream for a new rate |
| `{"id":4,"op":"start"}` | `"channels":2` for a two-channel stream; `"packing"` to set it by hand |
| `{"id":5,"op":"stop"}` | |
| `{"id":6,"op":"tune","hz":5300000000}` | the active band's LO, any Hz in its span; `"phase"`: `"keep"` or `"relock"`, by the stream's channels without it |
| `{"id":6,"op":"rephase","chain":1}` | one chain's LO path started again (`chain` 1 without it) |
| `{"id":7,"op":"gain","agc":true}` / `{"id":7,"op":"gain","lna":2,"lpf":9}` | |
| `{"id":8,"op":"filter","mhz":80}` | the active band's filter by hand; the filters stop following the sample rate |
| `{"id":9,"op":"filter_follow","on":true}` | every band's filter follows its sample rate (the default), or stays as it is |
| `{"id":10,"op":"occupancy","seconds":1,"per_second":100,"threshold_db":6,"keep":false}` | one occupancy report of the running stream, in the reply's `occupancy`; every field optional |

Events: `{"event":"state","state":STATE}` on every change, `{"event":"progress","text":...,
"fraction":0.4}` during a load, `{"event":"log","level":"info|warn|error","text":...}`; a
stream that ends on its own (overrun, lost source) is reported as an error in STATE.

```json
{"busy": null,
 "radio": {"loaded": true, "band": 1, "rf_band": "5g", "lo_hz": 5250000000, "sample_rate": 320000000,
           "capture_rate": 320000000,
           "bands_ready": [0, 1, 2], "bands_up": [0, 1, 2], "mt7975": null, "synth_locked": [true, true, true]},
 "stream": {"running": true, "packing": "half", "packing_manual": false, "link_mbps": 10000,
            "second_mbps": null, "interfaces": ["eth1"], "sample_rate": 320000000,
            "center_hz": 5250000000, "channels": 1},
 "rf": {"lo_hz": 5250000000, "agc": true, "lna": null, "lpf": null, "filter_mhz": 320,
        "lo_range_hz": [4647562500, 7508048460], "filter_follows_rate": true, "relocks": 21,
        "dcoc_out_of_range": []},
 "error": null}
```

`stream.sample_rate` and `stream.center_hz` label the spectrum axis; they change with tune,
band and configure.
