# w1700k_sdr

Linux driver and unit-side tools that run the W1700K's MediaTek MT7996
(PCI `14c3:7990`, primary interface) as an SDR receiver. The driver:

- loads the MCU firmware (ROM patch, then the WM, WA and optionally DSP RAM
  containers) over the WFDMA download rings;
- turns the WM event ring into a stream ring: 1536 RX descriptors cycling
  through a 1 GiB DRAM buffer of 8 KiB slices, mapped read-only by userspace;
- optionally sends every slice to the network as one UDP datagram, zero copy,
  by one port or by two at once;
- relays small word writes/reads to the firmware's mailbox page, also while a
  stream runs.

It runs our own firmware (`firmware/`), which takes its commands in that
mailbox page; the driver sends no runtime MCU commands. Three WFDMA rings are
bound: TX 16 (firmware scatter chunks), TX 17 (download commands) and RX 0
(download replies, then the stream).

Everything is polled; the driver requests no interrupt. It disables PCIe ASPM
(L0s/L1) on the device at probe, since ASPM limits device DMA to about
0.33 GB/s and the stream needs 1.28 GB/s.

Files: `pci.c` (device, ioctls, mmap), `pump.c` (stream pump), `export.c`
(UDP export), `export-paths.c` (which port an export by two sends each
datagram by), `fwdl.c` (download executor), `fwdl_wire.c` (download command
wire format), `fwdl-image.c` (container parsing), `dma-ring.c` (rings),
`wfdma.c` (WFDMA control), `mmio.c` (BAR translation), `ownership.c`, `led.c`
(the status LED's four emitters). The
clients are `probe.c`, `download.c`, `stream.c`, `ctl.c` and `ledd.c`
(`w1700k-led`, with its vocabulary in `ledd.h`), with
`client.h`. The ABI is `include/uapi/w1700k_sdr.h`.

## Build

```sh
# module, against a configured and built kernel tree
make -C platform/linux module KDIR=/path/to/kernel/build CROSS_COMPILE=aarch64-linux-musl-
# the four static clients
make -C platform/linux reader CROSS_COMPILE=aarch64-linux-musl-
```

Both write to `kernel/w1700k_sdr/build/`. Without arguments both use the
platform build (`platform/build/linux` and its Buildroot toolchain), as
`make sdr` at the top level does. The clients are C11, one source file each,
and must come from the same tree as the module: every client checks
`W1700K_SDR_ABI_VERSION` and the capability bits it needs and refuses to run
against a different driver (`mt7996-download --reset` excepted, so a new
client can reset an old driver before it is unloaded).

Host tests (C harnesses compiled with the host compiler, no hardware):

```sh
python3 -m unittest discover -s tests -p 'test_kernel_*.py'
```

## Device

`/dev/w1700k-sdr`, mode 0600. Every ioctl except `GET_INFO` needs
`CAP_SYS_RAWIO`. `read()` returns one JSON status line without touching the
device, also during a stream:

```json
{"abi":5,"driver":"w1700k_sdr","pci":"0000:01:00.0","online":true,"suspended":false,"dma_exposed":true,"streaming":false}
```

## Ioctls

| ioctl | what it does |
|---|---|
| `GET_INFO` | ABI version, capabilities, PCI identity, `max_read`, BAR0 size |
| `ACQUIRE_HOST` | band-0 host ownership (LPCR DRV_OWN, wait FW_OWN_STAT clear, ack). Needed by every device access; lost on `RESET_MT` |
| `DOWNLOAD` | one firmware container, format detected: the ROM patch (semaphore, regions, PATCH_FINISH) or a RAM container (regions, FW_START with the RAM type's working-PDA bit). The first call allocates and binds the rings, enables bus mastering and pins the module |
| `RESET_MT` | WiFi subsystem reset (`0x70028600` bit 0 pulsed, 20 ms per edge), then frees the rings and unpins the module. Refused while the stream ring is mapped or exported datagrams are queued |
| `READ_MEM` | diagnostics: up to 4096 bytes through the BAR translation, only inside the host CSR page `0x000e0000-0x000e0fff` (LPCR `0xe0010`, FW_STATE `0xe00f0`), ROM `0x00800000-0x0080ffff` or patch SRAM `0x00900000-0x0090ffff` |
| `STREAM_RX` | the stream pump, on the calling thread (below) |
| `EXPORT_PLAN` | the export of the calling file's next stream by two ports ([below](#by-two-ports)). Announced by `W1700K_SDR_CAP_EXPORT_PLAN` |
| `CTL` | up to 64 word writes then 64 word reads in `0x0090b000-0x0090fffc`; performed by the pump between sweeps while a stream runs |
| `LED` | the front status LED's four emitters (red, green, blue, white), each 0..255; the SoC's waveform generators dim the pins at 250 Hz (`led.c`). Announced by `W1700K_SDR_CAP_LED`. It is the board's, not the radio's: it works whatever a stream or a reset is doing, and the LED keeps its levels when the module is replaced |

## Clients

All print JSON lines on stdout and exit 0 on success, 1 on failure, 2 on a
usage error. Lines marked `attempt` are flushed before the device is touched.

```
mt7996-probe DEVICE ADDRESS LENGTH [--acquire] [--raw FILE]
  {"at":"attempt","address":"0x...","length":N}
  {"at":"read","pass":1,"ok":true,"word0":"0x...","word1":"0x...","last_word":"0x...","nonzero_bytes":N,"allones_words":N}
  FW_STATE is `mt7996-probe DEVICE 0x000e00f0 4` (word0; 0x7 = running).

mt7996-download DEVICE IMAGE --i-understand [--wa | --dsp]
  {"op":"download","image":"...","bytes":N,"container":"ram|patch|none","ram_type":"wm|wa|dsp",
   "start_sent":bool,"sem_get":N,"sem_release":N,"ioctl_rc":N,"errno":N,"errno_text":"...",
   "phase":N,"phase_name":"...","executor_result":N,"region":N,"offset":N,
   "tx_submitted":N,"tx_completed":N,"replies":N,"last_fw_state":"0x..."}
mt7996-download DEVICE --reset
  {"op":"reset","ioctl_rc":N,"errno_text":"...","was_dma_exposed":N,"rings_released":N,
   "stop_observe":N,"fw_state_after":"0x...","owner_after":"0x...","fw_own_stat_after":N}

mt7996-stream DEVICE --seconds S [--idle-ms N] [--go ADDR VALUE]
              [--stop ADDR VALUE] [--threads N] [--touch]
              [--data BYTES FILE] [--wrap] [--meta FILE] [--snap SLICES FILE]
              [--export IF SRC_IP DST_IP DST_MAC PORT [--link MBPS] [--queue N]]...
              [--ports N] [--drain-ms N] [--export-cpu N] [--cpu N]
              [--send SRC_IP DST_IP PORT]... [--format 16|14|8|7] [--piece BYTES]
              [--datagram BYTES] [--senders N] [--split]
  One {"at":"stream",...} line at the end (see stream.c for the fields).
  --export and --send each at most twice: two ports (below).
mt7996-stream DEVICE --info
  {"at":"info","abi_version":5,"capabilities":N}: whether the driver exports
  by two ports (W1700K_SDR_CAP_EXPORT_PLAN), for the host's controller.

mt7996-ctl DEVICE [--timeout MS] [ADDR=VALUE ...] [--read ADDR COUNT]
mt7996-ctl DEVICE --serve
  {"at":"ctl","ok":bool,"errno":"...","result":N,"via_pump":0|1,"writes":N,
   "read_address":"0x...","read":["0x...",...]}
  --serve takes one request per stdin line and answers each with one line.

w1700k-led DEVICE [--state FILE] [--done FILE] [--iface IF] [--brightness B]
w1700k-led DEVICE --demo [SECONDS] | --show H S B | --status
  The front status LED, started at boot (rcS) and left running: it shows what
  the unit is doing (docs/led.md has the legend; ledd.h the vocabulary and the
  colour maths, all in hue, saturation and brightness). It opens the device
  only for each change of the LED, so the module can be replaced under it.
  --status prints one {"at":"led",...} line: what it sees, and the look for it.

w1700k-key [--chip DEV] [--line N] [--listen ADDRESS] [--port N] [--state FILE] ...
  The reset button's service (not a client of the driver; keyd.c, with its
  logic in keyd.h): the paperclip key. It watches the button on the pin
  controller's line 0 through the GPIO character device, and when the button
  is let go does what the hold meant: switches the login key's slot off or on
  (5 s), opens it for a new key on TCP port 7722 (10 s), or erases it (15 s).
  The slot itself is kept by /usr/sbin/w1700k-keyslot; what the button is
  doing goes to /run/w1700k-key for the LED. init/README.md, "The paperclip
  key".
```

## Bring-up

Our firmware set (`make -C firmware`, `firmware/build/firmware.json`), as
`w1700k load` downloads it:

```sh
D=/dev/w1700k-sdr
mt7996-probe $D 0x00901000 4 --acquire           # host ownership
mt7996-download $D --reset                       # clean MCU state
mt7996-probe $D 0x00901000 4 --acquire           # ownership again after the reset
mt7996-download $D w1700k_rom_patch.bin --i-understand
mt7996-download $D w1700k_wm.bin --i-understand
mt7996-download $D w1700k_dsp.bin --i-understand --dsp
mt7996-download $D w1700k_wa.bin --i-understand --wa
mt7996-probe $D 0x0090f300 4                     # word0 0x4d57574f ("OWWM"): our WM's status block
```

Our WM is then driven through its mailbox page with `mt7996-ctl`
(`host/w1700k/wm.py`, `firmware/wm/wm.h`). Before `rmmod`, run
`mt7996-download $D --reset`: the module stays pinned while the device can
reach the rings.

## Streaming

`STREAM_RX` with `timeout_ms` 0 returns the geometry. Map the device with
`PROT_READ`, `MAP_SHARED`, offset 0 and length
`header_bytes + slices * slice_bytes`:

```
struct w1700k_sdr_stream_ring   (header_bytes, page aligned)
  u64 completed                 completions so far (load-acquire)
  u32 slots, slices, slice_bytes, header_bytes, reserved[10]
  u32 ctrl[slices]              per slice: descriptor ctrl, length in [29:16]
slice 0 .. slices-1             slice_bytes each
```

Completion `c` is in slice `c % slices`. A reader more than `slices - slots`
completions behind `completed` has been overwritten. Command replies also
pass through this ring, so completion numbers do not start at 0.

A stream: the host posts the STREAM radio command to our WM through `CTL`
(`host/w1700k/stream.py`); the WM arms the capture and enters its producer,
which waits for the go word. Then, as `stream.py` runs it:

```sh
mt7996-stream $D --seconds 604800 --idle-ms 300 \
    --go 0x0090f008 0x474f474f --stop 0x0090f008 0x504f5453 --threads 0 \
    --export eth1 10.77.0.1 10.77.0.10 aa:bb:cc:dd:ee:ff 7700 --ports 8 \
    --drain-ms 3000 --export-cpu 2 --cpu 3
mt7996-ctl $D --read 0x0090f000 64                     # the producer's result page, afterwards
```

The driver, already holding the device, writes the go word. The stream ends
at `--seconds`, on SIGINT/SIGTERM/SIGHUP,
after `--idle-ms` without data, on device removal or on a ring error. In every
case the driver then writes the stop word and keeps re-arming the ring until
`max(idle_ms, 300 ms)` pass without a completion (at most 5 s), so the
producer can drain its own TX ring. `kill -USR1` takes a `--snap` snapshot.

The export then has `--drain-ms` to send what it had not yet sent, a minute at
most (`W1700K_SDR_EXPORT_DRAIN_MAX`): the wait is made with the device held. A
caller that is killed meanwhile, or a device being removed, does not sit it
out. `mt7996-stream` reads a slice by the length its descriptor gives and
never past the slice: a completion that claims more is read as a whole slice.

### Export datagrams

One per completed slice, from `src_port + n % ports` to `dst_port`, IPv4 with
DF, UDP checksum filled by the MAC:

| bytes | content |
|---|---|
| 14 | Ethernet: `dst_mac`, the interface's address, `0x0800` |
| 20 | IPv4 |
| 8 | UDP |
| 16 | `struct w1700k_sdr_export_header`: `le32 magic 0x31524453` ("SDR1"), `le16 offset` (0), `le16 slice_bytes` (this completion's length), `le64 seq` (completion number) |
| n | the slice's bytes |

The interface needs scatter-gather and an MTU of at least `slice_bytes + 44`
(8236 for 8 KiB slices). The device's TX queue is the only flow control. An
export that falls more than `slices - slots - 64` completions behind passes over
what the device may be rewriting, resumes 256 completions behind the newest, and
counts what it passed over in `export_unsent`. By one port it used to end there
with `-ENOBUFS`, and a far end that had stalled for longer than the ring holds
(1.7 s of a 160 Msps stream in a 1 GiB ring) got nothing more of a stream that
ran on.

### By two ports

`EXPORT_PLAN` gives the next stream of the open file that calls it a second
path: `struct w1700k_sdr_export_plan`, whose `second` is another port's
`struct w1700k_sdr_stream_export` (its own addresses, ports and MAC; the
thread's CPU, the flags and the drain time stay path 0's, the stream's own
`export`). The plan is used once: that file's next `STREAM_RX` with a timeout
takes it, and closing the file forgets it, so a client that gives none
streams as it always did.

Each datagram then leaves by the path that has used the least of its link's
time (`export-paths.c`), of those whose port is up with its link and whose
transmit queue is not full. A path is given 97 %
(`W1700K_SDR_EXPORT_LINK_PERCENT`) of the less of its port's speed, read at the
start, and `link_mbps` (what its far end takes, such as a USB adapter that
passes less than the port links at), and runs at most 200 us ahead of that
rate. Equal links take turns, a link of twice the rate takes twice the
datagrams, and a path that stood still makes up at most a millisecond of its
link's time afterwards rather than burst. A port that loses its link gets
nothing until it has it again (a port without one frees whatever it is given);
the other carries what its share allows, and since such an export does not end
when it falls behind but passes over what the device may be rewriting, as a
`SHORT` one does, the slices it cannot carry are lost and the stream goes on.
`queue` puts a path's datagrams in another of its port's transmit queues (0, as
without a plan). The results are the stream's `export_*` totals; the kernel log
has a line per path at the end (datagrams, Mbit/s on the wire, the rate it was
given, the sends its port refused).

`mt7996-stream` asks for it with a second `--export` on another port; `--link
MBPS` and `--queue N` after an `--export` are that path's `link_mbps` and
`queue`, and are refused without a second path. A split stream by two ports
gives both twice, `--export` and `--send` (below). The result line's
`export` has `paths`, 1 or 2:

```sh
mt7996-stream $D --seconds 604800 --idle-ms 300 \
    --go 0x0090f008 0x474f474f --stop 0x0090f008 0x504f5453 --threads 0 \
    --export eth1 10.41.0.1 10.41.0.10 aa:bb:cc:dd:ee:01 7700 --link 4500 \
    --export eth2 10.77.0.1 10.77.0.10 aa:bb:cc:dd:ee:02 7700 --link 4500 \
    --ports 8 --drain-ms 3000 --export-cpu 2 --cpu 3
```

On the AN7581 the two 10 GbE (or 2.5 GbE) ports are on different QDMA engines:
`eth1` (GDM2) on QDMA1 and `eth2` (GDM4) on QDMA0, read in the Ethernet
driver's source. None of this has been run on a unit yet.

### The client's own senders

`mt7996-stream --send` sends the slices itself, from threads that follow the
mapped ring, through ordinary UDP sockets (the driver's export stays off). It
is for what the zero-copy export cannot do:

- `--format 16|14|8|7`: each raw slice requantised to that many bits per I/Q
  pair with a scale of its own (`include/hw/mt7996/iq_reduce.h`, NEON), under
  the magic `0x32524453` ("SDR2"): the same header, with `seq` in bits [47:0]
  of its last field, the format in [55:48] and the scale code in [63:56]. A
  slice is then 4096, 3584, 2048 or 1792 bytes. Events and packed slices leave
  unchanged under "SDR1".
- `--datagram BYTES`: a datagram carries as many whole slices as fit that much
  UDP payload, each behind its own header (two 14-bit slices in a 9216-byte
  MTU), which halves the cost of the network stack.
- `--piece BYTES`: every slice as datagrams of at most that many of its bytes,
  `offset` rising, for a path without jumbo frames.

The senders take completions in turn, a few at a time (`--senders`, default
2: two read more between them than three do). With `--cpu` the pump keeps its
CPU: the senders and the network device's NAPI threads stay off it while the
stream runs. Measured with the capture at 320 Msps, the SoC's memory bus lets
one sender read 0.60 GB/s of slices, two 1.0 and three 0.93, so the senders
carry 160 Msps (0.64 GB/s; all four formats, no slice lost, 20–45 % of each
sender's core idle) and not 320 (1.28 GB/s); reading further ahead of the
device than the slice in hand slowed the pump until the firmware overran.
In pieces, every rate from 80 to 239 thousand datagrams a second was clean
with the packets counted at the port (200 and 239 thousand for two minutes);
five runs in a row at 235 thousand once had the port transmit 0.1–0.2 % fewer
than the send calls accepted, for a reason not found.
A batch is four slices: what a sender has reduced must still be in the
512 KiB L2 the four cores share when the kernel copies it out (batches of 16
cost the 160 Msps case 15–25 % of each sender's core). Senders the ring
laps skip to the newest completions and count what they skipped (`"send"` in
the result line: `slices`, `reduced`, `datagrams`, `lapped`, `errors`, `busy`,
and `max_lag`, the furthest behind the device a sender took a completion).

`--send` given twice is two paths: two source and destination addresses,
which the unit's routing table puts on two ports (the port needs an address
in the destination's network). Each sender's sockets are on the two paths in
turn, so its batches leave by one path and the next, half each, whatever the
links; nothing is held to a rate. A batch whose path answers that its far end
is not to be reached (no route, the port down, the neighbour silent) goes by
the other path instead and is counted in `rerouted`; with one path such a
datagram is an error, as before. [measured on a W1700K: 320 Msps `split`, the
senders' part by two ports of 5 Gbit/s for 60 s, none skipped and no send
error; `rerouted` has not been seen to count on a unit.]

### Split streams

At 320 Msps neither path carries a reduced stream alone, so `--split` runs
both (`--export ... --send ... --format 14 --split`) on a stream whose radio
reduces 10 of every 16 chunks itself (the firmware's split schedule), or with
`--format 16` on one whose radio reduces 11 of every 16 to 8 bits of I and of
Q (the split16 schedule; the shift is then the one 8 bits need):

- The export is opened with `W1700K_SDR_EXPORT_SHORT` in its `flags` (the
  field that was `reserved`): it sends only completions shorter than a slice,
  zero-copy as ever, and skips the raw ones. Its thread then sleeps 20–50 us
  when it has nothing to send instead of polling, so it needs no CPU of its
  own; the client lets it run on every CPU but the pump's and gives it
  priority (it must run when it wakes, or the radio's chunks trail the
  others). A module without the flag refuses the stream with `EINVAL`.
  The radio's 8-bit chunk (4100 bytes) leaves as one fragment over the
  slice's two pages, not a page and 4 bytes: the MAC's transmit ring
  (1024 descriptors) took 337 such datagrams with three descriptors each,
  and the export then fell up to 22 thousand completions (0.14 s) behind;
  with two each it holds 504, and fell at most 12 thousand behind in 27
  streams of 5 s and 9 thousand in two of two minutes [measured on a W1700K on 2026-11-27, before this was brought to this tree; not yet run with this tree].
- The senders take only the raw slices and reduce them to format 14 (16).
- A third thread keeps the radio's shift (the mailbox word at `0x0090f00c`,
  written through `W1700K_SDR_CTL`, which the pump serves between sweeps)
  wide enough for twice the largest magnitude the senders saw in the last
  second, rising within a millisecond and falling after a second
  (`"split"` in the result line: the writes, and the lowest, highest and last
  shift).

Each sender has a CPU to itself where there are enough (4 CPUs: the pump on
3, the senders on 1 and 2, the kernel's network threads on 0), and while a
stream runs the senders and those network threads have priority over
ordinary processes (nice -10; the pump and the export thread -20). It
matters. Sharing their CPUs with the network threads, the senders lost them
for 2–12 ms some 26 times a second each, and with little room to make that up
they ran 10 ms and more behind 47 % of the time and up to 0.21 s; on their
own CPUs 94 % of their work is taken within a millisecond. The export thread
may run on the senders' CPUs too (short bursts, at priority): confined to the
one CPU everything else shares it fell half a second behind when that CPU
was busy and did not catch up. And at ordinary priority two busy loops on
the unit cost a 320 Msps stream a fifth of its slices while they ran; with
priority, none, the export 36 ms behind at worst.

Measured at 320 Msps on a 5 Gbit/s link (4.6 Gbit/s on the wire, a USB
adapter on the host) for five minutes: 47.7 million chunks, 29.8 million
exported and 17.9 million reduced by the senders, none skipped, none lost at
the host; the export at most 35 ms behind the device and the senders 32 ms,
against the receiver's wait of 250 ms; the WM 77 % busy, the WA 87 %, the
SoC's three other CPUs each about 70 %. (Ten minutes before the senders had
their own CPUs: 94.4 million chunks, none lost, but up to 0.14 s and 0.21 s
behind.) The radio taking 8 or 9 chunks of 16 instead of 10 leaves the
senders more than they can reduce.

## Hazards

- The first `DOWNLOAD`/`STREAM_RX` after loading allocates 1 GiB as
  131072 order-1 pages (no CMA): load the module early, before memory
  fragments.
- The rings stay allocated and the module pinned until `RESET_MT`. Removing
  the device resets the WiFi subsystem before unmapping; if a mapping or a
  queued datagram still exists then, the module stays pinned.
- A download command whose TX descriptor is never reaped makes every later
  `DOWNLOAD` and `STREAM_RX` fail with `EBUSY` until `RESET_MT`.
- Host reads or writes inside the WiFi power island (UMAC SYSRAM, PLE/PSE,
  LMAC) can hang the SoC and wedge the MT7996 until power is removed; that is
  why `READ_MEM` and `CTL` accept only the windows above.
- A stream holds the device: other ioctls wait for it, except `GET_INFO`,
  `read()` and `CTL`.
- Lossless export needs the AN7581 QDMA congestion drop
  (`TXQ_CNGST_DROP_EN`) off; airoha_eth enables it.

## License

GPL-2.0-only. `fwdl_wire.[ch]` and `tests/mt76_vectors.h`
derive from mt76 (Copyright (C) 2022 MediaTek Inc.) and keep its
BSD-3-Clause-Clear license, see `LICENSE.mt76`. The uapi header is
`GPL-2.0 WITH Linux-syscall-note`.
