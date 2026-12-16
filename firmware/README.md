# MT7996 firmware

Our firmware for the MT7996: a ROM patch, a WM image, a DSP image and a WA image, built from this
directory with no MediaTek file. `make -C firmware` writes them to `firmware/build/`:

| file | role | what it is |
|---|---|---|
| `w1700k_rom_patch.bin` | patch | only our three ROM hooks, no MediaTek body (`rom_patch/`) |
| `w1700k_wm.bin` | wm | our WM: the radio bring-up and band set-up, the stream producer, RF control (`wm/`, `radio/`, `stream/`) |
| `w1700k_dsp.bin` | dsp | the spectrum occupancy program, on each of the three DSP cores (`dsp/`) |
| `w1700k_wa.bin` | wa | our WA: the stream packer (`wa/`, `stream/`) |
| `firmware.json` | | role, file, size, sha256 and download flags of each, in download order |

Requirements: Python 3.10+, `clang` with the RISC-V target, `ld.lld`, `llvm-objcopy`,
`llvm-readobj`, `openssl` (AES for the container regions).

The MT7996's three processor types (WM, WA, DSP) are RISC-V (Andes). The ROM authenticates
neither the patch's hook table nor, behind our CRC hook, the RAM images, so our code runs from
the patch onward.

## ROM patch (`rom_patch/`)

The patch holds a 64-entry hardware instruction-redirect table; our container
(`patch.py` `build_own`) is an empty table and a blank security footer to which three hooks are
added. Each replacement runs our code, then a copy of the hooked instruction, then jumps back
into ROM after it; the build refuses an object with relocations and re-decodes its output.

- `hook-pdacrc-result.S` at ROM `0x008264e4`: makes `halWfdmaPdaCheckCRC` report a match, so
  our RAM containers load. The PDA idle, length and valid-bit checks still refuse a download
  that did not land.
- `hook.S` at ROM `0x00822b94`: repartitions the UMAC SYSRAM pool to ICAP 512 / PLE 64 / PSE
  128 banks with ICAP at position 0, so the capture engine owns pool bytes 0..1 MiB (MCU
  `0xe0400000`..`0xe04fffff`). Our WM's bring-up makes the ROM call it hooks.
- `hook-start-mask.S` at ROM `0x00838d6c`: the ROM starts no core until the WM, the WA and the
  DSP have each had a FW_START; the hook counts the DSP as started, so a set without a DSP image
  starts too (ours has one).

None of MediaTek's 26 ROM redirects is in it, and none of the eFuse "recovery" their 2025 and
later patches run. It loads on parts with unprovisioned security fuses.

The set is written for one ROM. A hook is a ROM instruction's address and the bytes found
there, the hooks call ROM functions by address, and so does the WM. In another revision of the
ROM those addresses are the middle of something else, and the ROM holds a routine that
programs eFuses. So `rom_patch/patch.py` names the ROM by the SHA-256 of its first 64 KiB (the
part the driver lets a host read), `firmware.json` carries that, and the host reads the ROM
after the reset and downloads nothing onto any other (`host/w1700k/radio.py`). The hash is
that of one hardware 2.1 unit. A radio that hashes otherwise is refused with the hash it has,
to report; `"unknown_rom": true` in the host's configuration loads all the same, for studying
such a revision and at that radio's risk.

## The WM (`wm/`, `radio/`)

- `wm/start.S`: entry from FW_START at `0x00916400`; records the core as the ROM handed it
  over, installs a trap handler (a faulting load or store is recorded and skipped, anything else
  parks the core) and sets its stack.
- `wm/wm.c`: drops the D-cache and invalidates the I-cache (the ROM leaves lines valid over
  CRAM, where our download then writes the radio code), takes the ROM's gp, sets both CPUs to
  720 MHz, sends the FW_START reply the ROM leaves to the started firmware, masks every
  interrupt source and publishes its status block at `0x0090f300` (`wm/wm.h`). Its main loop
  serves radio commands and runs the control interpreter (`stream/ctl.h`).
- **Radio commands** (`radio/radio_cmd.h`), posted by the host in the status block and
  acknowledged there with a result, the first hardware failure and the time taken:
  `BRINGUP` (the radio from cold), `SETUP band lo bw` (the band at an LO in Hz and a bandwidth
  class: 20, 40, 80 or 160 MHz for 40 to 320 Msps, and on band 2 also 320 MHz, captured at
  640 Msps of which the stream keeps every other sample;
  everything MediaTek's channel set wrote, computed from those, the synthesizer by TUNE's own
  program, then the RX DC-offset calibration; no channel numbers), `RATE band bw` (the bandwidth
  alone: no synthesizer, no DCOC, LO and filter kept), `DCOC band` (the DC-offset calibration at
  the current LO and filter), `CAPTURE band bw` (the capture path and the MAC receive enable),
  `SELECT band`, `STREAM packing [paths]` (acknowledged when the stream ends; `paths` 2 leaves
  ICAP0's packer off, so that a beat is both of the band's capture paths, chains 0 and 1, at
  two sample times each: two channels at the band's rate, which cost what one costs at twice
  it; refused at the 320 MHz class, whose capture is another datapath), and `STEP` for
  development. The LO (TUNE: any Hz the synthesizer reaches, on its 2-LSB grid; HOLD: the same by
  the frequency words alone within 16 MHz of the last lock, 12 on band 0, the lock and with it the
  phase between the band's chains kept; REPHASE: one chain's blocks off and on, which lands its
  LO in either of its two phases against the others), the analog filter
  (FILTER), gain and trim are RF commands of their own; the filter is independent of the
  bandwidth and no SETUP or RATE touches it.
- **The radio code** (`radio/`, in a CRAM region at `0xe0040000`, above the ROM's download
  buffers): MediaTek's cold initialisation and channel set, decoded record for record against
  its traced cold load and written from the register headers (`include/hw/`), each module
  checked access for access against that trace on the host (`radio/tests/mock.c`):
  - `patch_init.c`: what MediaTek's ROM patch does at download (CBTOP and XO, pin mux, the
    CONN AFE calibration pulse of every band, the A-die TOP init by chip ID, pads and CONN
    switch, the A-die eFuse trims, read through the ROM's read-only reader), after it has
    identified the board (`radio.h` `radio_bands`, see "Boards" below);
  - `bandinit.c`: the common PHY init (FEM and antenna-switch pin mux), the per-band PHY init,
    and the tail (FEM outputs, crystal trim);
  - `rfinit.c`: calibration item 0 (the A-die RF init tables) with R-cal and the RC
    calibration;
  - `chanset.c`: SETUP, MediaTek's receive-only channel set driven by the LO and bandwidth
    alone (per-frequency-group A-die tables, PHY table B, the RX front end, the D-die RX setup,
    the RX gain offsets; the synthesizer by `rfctl.c`'s TUNE program, run by `rfrun.c`), and RATE
    (the same without the synthesizer); band 0 at 80 and 160 MHz is ours, MediaTek's 2.4 GHz
    tables ending at 40 MHz (`chanset.h`);
  - `dcoc.c`: the RX DC-offset calibration, at SETUP and on its own command;
  - `capture.c`: the capture path as MediaTek's SPECTRUM command leaves it;
  - `rfctl.c`: RF command programs (tune, gain, filter, trim, status, locks, band switch); band
    0's 320 MHz filter is the MT7976's widened code 3 (`include/hw/adie/mt7976.h`);
  - `stream_arm.c`: the capture route and ICAP0 around a stream;
  - `hal.h`, `hal_wm.c`: the only hardware access: D-die loads and stores, one A-die SPI
    transaction per access, delays, polls, a failure record.
  Reception uses only what the receive path needs: no transmit calibration, no TX power, no
  TTG IQ calibration (its filters are after the capture tap), MAC transmit kept disabled.

## Streams (`stream/`)

- `producer.c`, linked into the WM at `0x00930000` and entered by the STREAM command with the
  packing schedule's code and interrupts off: waits for the pump's go word, runs
  ICAP0 as a ring over the 1 MiB partition, follows its write pointer (CR9) and publishes each
  8 KiB chunk on MCU_DMA0 TX ring 0, which lands in the host's WFDMA RX ring 0. It runs until
  the stop word (same address as the go word) or an overrun, drains TX0 before stopping ICAP
  and writes its results at `0x0090f000`. Between chunks it runs slices of control programs.
- `ctl.h`: the control mailbox at `0x0090f400` and its resumable interpreter: RF commands
  (expanded by our WM's builder, `radio/rfctl.c`) and raw ops (MMIO and A-die SPI reads and
  writes, delays, polls) for development and register discovery. A slice never waits, so a
  retune does not stall a 320 Msps stream.
- `packer.c` and `pack.S`, linked into the WA at `0x1001a400`: 28-bit packing, 8 words to 7,
  so 320 Msps fits one 10 GbE link; the producer raises the WA through a soft-interrupt slot.
- `layout.h`: every fixed address and protocol word; `blob.py`: the compile/link recipe and the
  packing schedules, a table in both images that the STREAM command indexes, over a period of
  32 chunks (raw; half = WM 8 + WA 8, for 320 Msps; full = WM 16 + WA 16, every chunk, up to
  160 Msps, where each packer is 62 % busy; split = WM 9 + WA 11 reduced to 14 bits, see below;
  split16 = WM 10 + WA 12 reduced to 16).
- `reduce14.S`: the split schedule's kernel. A 320 Msps stream on a link too slow for half
  (5 Gbit/s) must have every chunk at 14 bits per sample pair, and neither the radio's cores nor
  the SoC can requantise all of it; so the packers reduce 10 of every 16 chunks here (7 bits of I
  and of Q under one shift per chunk, two samples folded into a word and those packed 8 to 7:
  3584 bytes and a trailer naming the shift, `include/hw/mt7996/iq_format.h`), and leave 6 raw
  for the SoC. 87 instructions per 16 samples against the pack's 75. The WM takes 9 of every 20
  such chunks and the WA 11: at 10 each the WM, which also publishes every chunk and runs the
  control programs, had no time left at 320 Msps, and a retune during a stream took seconds;
  the WA, which only packs, is 97 % busy with its 11. The shift comes from the host (the mailbox word `MT7996_PROBE_WM_SHIFT`,
  which the producer relays to the WA): the cores have no cycles left to measure a chunk's
  level, and the SoC sees the level in the chunks between. `tests/test_firmware_kernels.py`
  runs this code and `pack.S` from their machine code against the format's model.
- `reduce16.S`: the same at 8 bits of I and of Q, two samples to a word and nothing folded
  (4096 bytes and a trailer, shift 0 to 6): the split16 schedule's kernel in both cores.
  67 instructions per 16 samples against reduce14's 87; on a W1700K at 320 Msps a chunk costs
  the WA about 11,300 to 11,500 cycles where reduce14 costs it 13,000, and the WM 11,500 to
  11,800 against 13,500. So split16 has
  the radio take 22 of every 32 chunks (WA 12, WM 10), and the SoC reduces the 10 between to
  16 bits: 11 of every 16 where split has 10. A thirteenth chunk for the WA or an eleventh for
  the WM overran within a second of every start. [All of this measured on a W1700K on 2026-11-27, before this was brought to this tree; not yet run with this tree.]

## Occupancy (`dsp/`, `stream/occ.h`)

What is in the air around the LO, worked out on the radio itself beside a stream, from samples
that never leave the chip for it. The host asks with `w1700k occupancy`
([`host/w1700k/README.md`](../host/w1700k/README.md), "Occupancy").

- `stream/occ.h`, in the WM: now and then the chunk the producer published last is copied from
  the capture ring into DSP core 0's memory by MEM_DMA, the DMA engine beside the one that carries
  the stream (8 KiB in 7 us, no CPU touching a sample), and the core is asked for its spectrum.
  It is a step at a time, and a step is taken once in 1024 idle calls of the control interpreter:
  the producer's loop is not touched and no step waits. The host turns it on and reads the reports
  in the mailbox page (`0x0090b000`, `include/hw/mt7996/probe_page.h`). The copy path was found
  by a contributor, whose test harness for it is in [`tools/dsp/`](../tools/dsp/README.md).
- `dsp/occ.c`, on the core (RV32IMAF, 640 MHz): the chunk's mean off, 32 Hann-windowed 64-point
  transforms averaged into 64 bins, and per bin the sum, the largest, how often the bin was busy
  (more than a threshold above its noise in that snapshot) and how often strong (busy, and within
  20 dB of the snapshot's strongest busy bin: a transmission, not another's skirts). The noise is
  found, not set: a shape over the bins times a level a snapshot, because the receiver's AGC
  moves the noise by tens of dB from one chunk to the next. The level is the 8th smallest bin
  against the shape. The shape is what the quiet snapshots share: the first 64 are kept, grouped
  into those that are each other at another gain, and the largest group's median is the shape
  (it then follows every quiet snapshot). The file's head says why each part is there, what was
  tried before, and what the program cannot see.
- `dsp/start.S`: the core's start (memory windows, stack, trap record). The image is the same
  on all three cores; the other two run it and are asked nothing.

Measured on a unit (hardware 2.1): one snapshot costs the core 0.37 ms, and learning the shape
9 ms once. Beside a stream it takes about 100 snapshots a second at 40 Msps, 68 at 160 Msps
(every chunk packed) and 40 at 320 Msps (split), and the stream is none the worse: no slice lost,
and the producer at most 4 chunks behind the capture at 160 Msps and 8 at 320 with it on, 3 and 8
with it off. Its busy shares at 2.4 GHz were within 0.04 in every bin (0.02 on average) of the
same rule worked out on the host from every chunk of the same six seconds, 600 snapshots against
117,200 chunks, and the shape it learned within 0.7 dB of the host's. On the 6 GHz radio with
nothing in the air all 64 learning snapshots were the quiet group and no bin was busy in 300.
Over 160 MHz of a crowded 2.4 GHz band only 3 to 6 of 64 were quiet: the report says so.

A DSP core's memory must not be touched while the core is held in reset: the radio's bus hangs
until a power cycle (`include/hw/mt7996/dsp.h`). The WM reads the cores' enable and reset words
first, and a set loaded without the DSP image leaves them in reset: occupancy then says so and
touches nothing (also seen on the unit).

`tests/test_firmware_occ.py` runs both halves on the host: the program on bands it makes up,
whose truth it therefore knows (gain jumping 20 dB between chunks, a filter's shape, a converter's
offset, a tone a third of the time, a transmitter with skirts, a band too crowded to learn from),
and the WM's steps against a model of the engine and the core.

## The WA (`wa/`)

Our WA sets up its own memory attributes and caches (it leaves reset with both off; the packer
reads the pool through the D-cache), then polls the soft-interrupt action word and calls the
packer when the producer raises it. Our WM starts the WA for the first half-packed stream, once
the radio is configured: a WA started earlier leaves the receiver without antenna signal. Its
status block is at `0x0090f3e0`.

## Containers (`own.py`, `container.py`, `aes.py`)

`container.py` seals code into the RAM container format (one AES-128-CBC region per memory, an
empty release envelope, the outer CRC32). The WM container holds three regions (ULM1 entry, the
producer, CRAM), the WA container two (entry, packer).

## Boards

The bring-up identifies the board once the XO is up and the A-dies' chip IDs are read, from the
strap's A-die combination (`include/hw/mt7996/conn.h`), and brings up its bands
(`radio/radio.h` `radio_bands`):

- **677**, an MT7976 and two MT7977 (the W1700K, the XR1710G): all three bands, every step as
  decoded from MediaTek's traced cold load. Pinned: the host test holds the SHA-256 of
  everything such a board is sent (`tests/test_firmware_radio.py` `PINNED_677`).
- **577**, an MT7975 and the same two MT7977 (the W1701K): bands 1 and 2 only, and only with die
  0 the MT7975 `0x79758a02`, dies 1 and 2 MT7977s the bring-up knows, SKU 1 and an E2 D-die.
  Dies 1 and 2 get every step a 677 board's get. Die 0 is left as the ROM leaves it: of it only
  the chip ID is read, nothing is written and no eFuse byte of it read, unless its bring-up is
  asked for (below; MediaTek's own patch and WM treat 577 differently from 677 on die 0 alone:
  the W1701K's stock firmware, disassembled [static]). Band 0 takes no command: SETUP, RATE,
  DCOC, CAPTURE, SELECT, the steps of it and every RF command are refused as a bad argument,
  and so are the channel set's background-receiver and MAC flags, which write band 0's words.
  The state word has `RADIO_STATE_OFF(0)`. Of band 0's D-die blocks only the words every band's
  own steps write are written, as MediaTek's are: the band-0 / band-1 PLL clock-gate pulse of
  each band's PHY init and the gain-step mirror words of each channel set. Run on one W1701K
  since 2026-11-25 (`docs/boards/w1701k.md`).
  **Die 0 by stages, when asked** (experimental; each stage run on one W1701K, 2026-11-26, and
  band 0 streams through the host's own load, `docs/boards/w1701k.md` "The 2.4 GHz die by
  stages"): BRINGUP's argument (and
  PATCH_INIT's and XO_ID's) asks for the MT7975's bring-up up to a stage (`radio_cmd.h`
  `RADIO_MT7975_*`): TOP (the patch init's AFE pulse, TOP init and trims), INIT (band 0's PHY init
  with the MT7975 TOP-init branch, its RF init and RC calibration, the tail's FEM and E90 words),
  ON (band 0 on: SETUP with the MT7975's channel-set A-die part and synthesizer, its DCOC, and
  every RF command in the die's own form but HOLD, which is refused). Each is MediaTek's, decoded from the unit's stock firmware
  (`include/hw/adie/mt7975.h`), and the host test holds it access for access to the decodes from
  die 0's measured power-on image (`tests/data/mt7975`). Without the argument nothing changes.
- Anything else is refused before any A-die write, with the strap or the word not taken in the
  failure record.

The development step `XO_ID` runs the identification alone (CBTOP, the XO, the chip IDs), with
no A-die written.

## Hazards

- The ROM's download writes its command packets into 2 KiB buffers in CRAM below `0xe0040000`;
  code loaded there is corrupted (`include/hw/mt7996/mcu_map.h`).
- A read of an address that does not answer faults our WM's load; the trap handler skips it,
  and such a read returns nothing usable.
- Register hazards are marked `HAZARD:` in `include/hw/`.

### The guard

Our WM runs raw programs for a host: any MCU address, any A-die register, and a call to any
address. A few of those are not a host's to reach by mistake, so our WM starts **locked** at
every load, and locked it does not run a raw op of a host's program that reaches
(`stream/guard.h`, the list as it is):

- the MAC's transmit and receive disables (written by the radio code alone), a chain's
  transmit blocks or transmit detectors, and the external front end's pins;
- the eFuse controller, read or written;
- the CONN semaphores, read or written (a read takes one), a capture route grant, a raw
  chip-select, and the A-die reads and writes that the headers mark as wedging a die;
- a die that is off on this board (the W1701K's die 0, an MT7975): only its TOP sentinel and
  chip ID are read, nothing else reaches it. This one is judged as each A-die transaction starts
  (`stream/ctl.h` `ctl_adie`), from our WM's radio state word, so it holds once a bring-up has
  identified the board, and an RF command's program is judged by it too. Once a stage of that
  MT7975 is asked, its own map rules instead: no unaligned index, no bank above k 3, no TOP
  0x200..0x2ff; while band 0 is off, reads only; with it on, no write to the transmit template,
  none that sets a transmit block in a chain-state word, none to TOP 0x070.

Such an op ends its program with status 9, "denied". A call (`WM_CALL`) goes into our own
image and nowhere else; a refused one is counted in the status block. The firmware's own
programs, which an RF command is made of, are not judged.

`"raw_access": true` in the host's configuration writes the unlock word after every load, and
the guard is lifted until the next one: for development, such as code of your own loaded and
called on the WM. The guard keeps a mistake out. It is no protection against the host, which
loads the firmware and can unlock it, and it lists what is known to be dangerous, not
everything that might be.
