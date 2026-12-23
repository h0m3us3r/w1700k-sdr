# Platform: what runs on the W1700K's SoC

The unit boots in three stages:

```
stock U-Boot (vendor, first stage, never replaced)
  -> our U-Boot, the loader     FIT in the `loader` partition, read by stock's bootcmd
  -> our Linux                  FIT in UBI volume `fit`, root SquashFS in volume `rootfs`
```

Linux runs from a read-only SquashFS under a RAM overlay, loads the
`w1700k_sdr` driver at boot, brings up the management port (`lan3`,
192.168.1.1/24) and the 10 GbE IQ port (`eth1`, 10.77.0.1/24, MTU 9216), and
starts Dropbear for key-only root logins. Nothing at startup writes NAND.

## Building

`make` in the repository root builds everything in order; the pieces are:

| Step | Script | Output (under `platform/build/`) |
| --- | --- | --- |
| toolchain | `rootfs/build.py toolchain` | Buildroot cross toolchain, packages and host tools in `buildroot/` |
| linux | `linux/build.py` | `linux/arch/arm64/boot/Image`, `linux/sdr/an7581-w1700k-sdr.dtb` |
| sdr | `make -C linux module reader` | `kernel/w1700k_sdr/build/`: the module and the four clients |
| rootfs | `rootfs/build.py image` | `buildroot/images/rootfs.squashfs` with the driver and clients |
| loader | `loader/build.py` | `images/w1700k-loader.itb` (and `mkimage/`) |
| images | `images.py` | `images/w1700k-system.itb`, `w1700k-recovery.itb`, `rootfs.squashfs`, `durable-w25n04kv.ubifs`, `durable-w25n04lv.ubifs` |
| dumper | `dumper/build.py` | `images/w1700k-dumper.itb` |
| restorer | `restorer/build.py` | `images/w1700k-restorer.itb` |

A first build downloads about 500 MB of sources and builds a GCC toolchain;
on a 20-core host the whole `make` takes about ten minutes plus the downloads.
Later builds redo only what changed (a no-change platform build takes seconds). Each script logs to
`platform/build/logs/` and prints the end of the log when a command fails.
`JOBS=N` limits parallel jobs. `make clean` keeps downloads and prepared
sources; `make distclean` removes `platform/build/` entirely.

Host requirements: a C compiler, make, git, patch, Python 3.10+, perl, rsync,
bc, cpio, unzip, xxd and the usual Buildroot prerequisites. Bison and flex are built
by Buildroot. If the host's `install` is not GNU coreutils (some distributions
ship uutils), `gnuinstall` or `ginstall` must exist. Buildroot also builds its
own `tar` where the host's is older than 1.35 (quinlansls asked why, in
[issue 11](https://github.com/h0m3us3r/w1700k-sdr/issues/11)), and takes
package sources from its own mirror before the packages' sites: with the
default order a build waited for hours on a download from mpfr.org, as
vampjaz reported in
[issue 9](https://github.com/h0m3us3r/w1700k-sdr/issues/9).

## Sources

[`sources.json`](sources.json) pins every upstream input: Buildroot by tag and
commit, Linux and U-Boot by tarball SHA-256, the OpenWrt tree (kernel patches,
the Airoha device tree and the RTL8261N PHY firmware generator) by commit, the
PHY firmware's own generator files and output by SHA-256, and the RTL8261CE's
firmware file (the W1700K2's PHY) from linux-firmware by commit and SHA-256.
[`fetch.py`](fetch.py) downloads and checks them; `W1700K_OPENWRT_GIT` points it
at another OpenWrt repository (for example a local mirror) while still
requiring the pinned commit.

An archive can name `mirrors`, tried in order after its `url`: the file is the
same wherever it comes from, since it is held to its SHA-256, so a mirror is
trusted with nothing. U-Boot's has them because the site its releases came from
(`ftp.denx.de`) stopped answering, as quinlansls reported in
[issue 37](https://github.com/h0m3us3r/w1700k-sdr/issues/37); the project now
publishes only archives generated from its git, which are other bytes under
another name. If no address gives an archive, a copy from anywhere put into
`platform/build/downloads/` under its name is checked and used the same way.

## Layout

| Directory | Contents |
| --- | --- |
| `rootfs/` | Buildroot configuration and the overlay: init scripts, network and storage configuration, `verify-storage`, the `durable-*` helpers, `system-update` |
| `linux/` | kernel configuration, the board device tree, our kernel patches, the Linux BMT binding, `board_check.py` |
| `loader/` | our U-Boot: defconfig, default environment, device tree, patches, the U-Boot BMT binding |
| `dumper/` | the write-free dumper: defconfig, environment, device tree, patches; it links the loader's BMT binding read side only, with `bmtdetach` for raw dumps |
| `restorer/` | the restorer that writes a backup back: defconfig, environment, patches (`nandsync`); the dumper's device tree |
| `patches/` | U-Boot patches the loader, the dumper and the restorer all carry (among them the W25N04LV and the part named at probe) |
| `bmt/` | the vendor bad-block translation and replacement engine, shared by our U-Boots and Linux, and its C test harnesses |
| `bootstrap/` | the initramfs `init` that mounts the root |
| `partitions.py` | the NAND parts and layout, generated into both device trees and the BMT policy header |

## NAND

512 MiB SPI-NAND: a W25N04KV (128 KiB blocks, 2 KiB pages) or, on some
W1700K2s, a W25N04LV (256 KiB blocks, 4 KiB pages). Offsets are vendor-logical:
every stage translates them through the vendor's bad-block tables (BBT shift,
then BMT substitution) exactly as stock U-Boot does, so all stages agree on
where a partition is. The partitions are the same bytes on both parts, every
boundary on a 256 KiB block; the UBI volumes are sized per part.

The vendor reserve is 250 blocks on the W25N04KV, fixed by the 250-entry tables.
On the W25N04LV it is what stock's boot computes from the factory bad-block
markers: 163 good blocks counted down from the last, plus the factory-bad
blocks among them (U-Boot `0x81e1b540`), and the BMT checksum covers that many
entries. That rule is read from the W1700K's stock U-Boot, which does not know
the W25N04LV; a unit with that part ships a newer one, and nothing here has
read its tables yet. Tables that do not validate under the rule are refused,
never rewritten.

Stock divides the chip into its boot stages, two 64 MiB firmware slots
(`tclinux` at 0x600000 and `tclinux_slave` at 0x4600000, each a whole copy of
the stock firmware) and a UBI of its own behind them. Everything of ours lies
in the first slot. The second slot and stock's UBI are one partition, `stock`,
that no stage of ours writes: it is read-only in both device trees and outside
the range the BMT layer lets the loader and Linux write, so only the restorer
can put anything there. (Until November 2026 `durable` was 32 MiB at 0x3800000
and reached 18 MiB into the second slot; `init/README.md` says how a unit
installed then is moved.)

| Partition | Offset | Size | Contents | Linux |
| --- | --- | --- | --- | --- |
| `bootloader` | 0x0000000 | 2 MiB | vendor BL2/BL31 and stock U-Boot | read-only |
| `uenv` | 0x0200000 | 2 MiB | stock U-Boot's saved environment | read-only |
| `calibration` | 0x0400000 | 2 MiB | identity and radio calibration | read-only |
| `loader` | 0x0600000 | 256 KiB | our U-Boot FIT, as stock boots it; written through stock U-Boot only | read-only |
| `loader-b` | 0x0640000 | 768 KiB | a newer U-Boot FIT, delivered over ssh and started by the first (below) | read-only |
| `system` | 0x0700000 | 35 MiB | UBI: `ubootenv`, `ubootenv2`, `fit`, `rootfs` | attached read-only |
| `durable` | 0x2a00000 | 28 MiB | UBI: `durable`, a UBIFS for persistent files, and for a root update on its way in (below) | detached; `durable-open` |
| `stock` | 0x4600000 | 376 MiB | stock's second firmware slot (`tclinux_slave`, a whole copy of the stock firmware) and stock's own UBI behind it, as the factory left them | read-only |
| `reserved-bmt` | 0x1be00000 | 66 MiB | vendor bad-block reserve pool | read-only |

Writes program erased pages directly, in ascending order, and read each page
back: a block's state is known from an erase in the same boot or, the first
time it is written in a boot, from reading its pages down to the highest one in
use (UBI keeps its free blocks erased across boots). One program per page, one
erase per block reused. The BMT layer replaces a block only when a program or
erase fails (journalled in the block after the BBT, so an interrupted
replacement recovers on the next boot), and only ever writes inside
`system`..`durable` (the loader also `loader-b`, never `loader`; the restorer:
`uenv`..`stock`, except `calibration`). It
writes only while the BBT is the reserve's first good block, as the vendor
places it: otherwise the pool it computed is not the one stock computes. A set
factory marker is read twice in the pool scan (the byte has no ECC). Before
anything is written, the installer and the restorer check that the pool stock
U-Boot printed at its boot in the same run (`bmt pool size: N`) is the one our
U-Boot computed. Linux waits for the chip by polling its status with `udelay()`
(patch 0012): the kernel had no high-resolution timers when that was written, so
a sleeping poll took a 4 ms tick per page. It has them now (`receiver.config`,
for the stream's export and senders); the busy-wait is as it was.

## The 10 GbE ports' PHYs

The W1700K2's RTL8261CE takes a firmware patch (`rtl_nic/rtl8261c.bin`, built
into the kernel) that the PHY driver writes into it over MDIO: 4714 register
operations. Two of our kernel patches are about that.

- **0013, the patch arrives whole, and every time.** The driver as backported
  wrote an entry of the file only when the register did not already read that
  value. The patch's code is a run of writes to one register (`0xa438`), each
  taking the next address, so every word left out put the rest in the wrong
  place, and the PHY came out of its first start after boot with a damaged
  patch. The driver also loaded the file once per boot, while the PHY's reset
  line drops it whenever the port is taken down, so a port brought up a second
  time ran without any. Now every entry is written, on every start of the port.
- **0014, the bus is not slow.** The PHYs sit on the switch's MDIO bus, whose
  accessors slept between polls for the end of a transaction: a 4 ms tick each
  without high-resolution timers (which the kernel then lacked), 38 s for the
  patch, during `w1700k-network` at boot and so before the SSH server started.
  They poll with `udelay()` now, and the port starts in under a second.

Measured on a W1700K2 whose IQ port is cabled to an RTL8159 USB adapter (which
does not train at 10GBASE-T here: both ends try three times, then agree on
5 Gbit/s):

| | before | with 0013 and 0014 |
| --- | --- | --- |
| SSH answers after a reboot | 50 to 80 s into the boot | 10.5 s |
| IQ port linked after a reboot | 92 to 124 s after Linux resets the PHY, at 5 Gbit/s or, with 5 and 2.5 Gbit/s failing three times each as well, at 1 Gbit/s | 18 s, at 5 Gbit/s (5 boots of 5) |
| IQ port linked after `ip link set eth1 down; up` | 20 s, the PHY unpatched | 18 s |

10GBASE-T between two patched PHYs was tried with a cable between the unit's
own two 10 GbE ports (`eth1` to `eth2`): both linked at 10 Gbit/s on the first
attempt, 5 to 6 s after the second port started. A 160 Msps raw stream
(5.2 Gbit/s) sent to `eth2`'s address crossed it for 30 s, 2.35 million frames,
with no CRC or other receive error counted. That loop cannot show the whole
9.75 Gbit/s of a 320 Msps stream: every frame sent comes back in, the CPU that
handles the QDMA takes about 86,000 of them a second, and the export stops
after two seconds as it falls behind at that same rate (5.4 Gbit/s; one 200 ms
sample reached 9.5). Cabled to a second W1700K instead (stock firmware, nothing
else connected to it), the same stream ran for two minutes at a mean of
9.66 Gbit/s: 19.48 million frames, 150.8 GB, no transmit error or drop, the
link at 10 Gbit/s throughout. What that unit made of the frames was not looked
at.

A register reader for the unit needs no driver support: `SIOCGMIIREG` on
`lan3`, whose own PHY is on the same bus, reaches any address on it, clause 45
included (PHY 8 is `eth1`'s, PHY 5 `eth2`'s; extension register `0x801e`, read
through `0xa436`/`0xa438` in MMD 31, is `0x2215` with the patch and `0x0015`
without).

## A far end that holds a port back

A link partner that cannot take what a 10 GbE port sends holds it back with
pause frames (IEEE 802.3x), and the port's MAC obeys. The stream's datagrams
then wait in the SoC's packet switch (the PSE), which has 16,384 pages for all
ports; past its thresholds it drops what arrives, after the driver's queue, so
the driver is refused nothing. Two of our kernel patches make that visible and
a setting, and `w1700k`'s stop says what the ports did not send
(`host/w1700k/README.md`). Neither stops the drops.

- **0017, `eth2`'s share of the packet switch, and its drops counted.** The
  driver gave each queue of `eth2`'s port (GDM4) 64 pages of its own, one page
  short of two of the stream's 8 KiB frames (one takes 33 pages [measured: the
  free-page count falls by 33 and 65 as a stream runs]); `eth2` gets 256. That
  does not stop `eth2`'s drops, and what else it does is not settled (below).
  The packet switch's own drop counters for the two paths to the ports (CDM1
  for `eth0` and `eth2`, CDM2 for `eth1`) are read out as `pse_cdm_drops` in
  `ethtool -S`, beside `gdm_tx_drops` and `qdma_tx_drops`; a frame the
  hardware marks dropped in the driver's ring is counted in `tx_dropped`.
- **0018, pause is a setting.** The PCS driver switched the MAC's flow control
  on in both directions whatever the link had agreed. It follows the link now,
  and `ethtool -a` and `ethtool -A` read and set it (`ethtool -A eth2 autoneg
  off rx off tx off` makes the port ignore pause frames: what the far end
  cannot take is then lost there, not here).

Measured on a W1700K2 whose two 10 GbE ports are cabled to two RTL8159 USB
adapters that share one 10 Gbit/s USB link, 10GBASE-T on both
[2026-12-22 and 12-23]:

| | unpatched kernel | with 0017 and 0018 |
| --- | --- | --- |
| 320 Msps `split16` by `eth2` alone (5.4 Gbit/s), a minute a run, 240 to 850 pause frames a second | 0, 97, 737 and 1,614 frames dropped in the packet switch, counted nowhere | 0 to 5,133 in nine runs (0, 0, 1, 189, 276, 2,101, 2,209, 2,451, 5,133): as before, each counted in `pse_cdm_drops` |
| 320 Msps `half` by both ports (9.7 Gbit/s offered, the adapters take 8.1), 34,000 and 42,000 pause frames a second on the two | 16 % of the datagrams dropped in the packet switch, every counter the kernel shows at zero | the same 16 %, counted in `pse_cdm_drops` (494,835 of 3,036,332 in 19 s) |
| `ethtool -A eth2 autoneg off rx off tx off`, then `on` | not supported | the MAC's two flow-control bits clear, and set again |
| `eth2` alone as in the first row, the port told to ignore pause frames | | none dropped in the unit in three runs; the adapter missed 7,351 to 11,880 of about 8.26 million |

What makes `eth2` drop where `eth1` does not is not found. `eth1` alone, as in
the first row and under 130 to 470 pause frames a second, dropped none in
twelve runs. The drops stay with the unit's `eth2` when the two adapters are
exchanged between the ports (four runs of each port each way: `eth2` 697 to
5,515, `eth1` none). It takes the pause frames: with the port ignoring them the
unit dropped nothing in six runs (three on each of the two kernels below), and
the adapter missed 0.05 to 0.17 % instead, where the unit loses 0 to 0.07 %
when it obeys them. It is not the
packet switch running out of pages, which `eth1` shares.

The larger reserve does not stop it. The same kernel built with the driver's
64 pages was flashed between runs on the same unit and cabling: 0 to 5,515
frames dropped a minute in sixteen runs with 64 pages (the unpatched kernel's
four among them), 0 to 5,133 in nine with 256, no difference shown (an exact
rank test: p = 0.39; the later 64-page runs had no 256-page run in the same
hour). What it may do was seen once on each kernel: with `eth2` alone offered
9.7 Gbit/s and dropping 19 % of it, and the unit pinged every 10 ms on `eth1`,
on `eth2` and on its management port, no ping was lost on any of them with 256
pages (on `eth2`, 1,398 of 1,398 answered in the 14 s of load), and with 64
pages `eth2` lost 242 of 1,367 while the other two lost none. One run each, a
day apart: a lead, not yet a result.

What the patches do not do is make the packet switch push back on the driver.
Marking every frame no-drop and taking the ring's own drop off was tried on
the same unit: the packet switch dropped as much as before, the driver was
still refused nothing, completions were held up, and two of three 320 Msps
`half` streams by two ports ended in an overrun after six seconds. It is not
in the tree.

### Updating the root without a console

Linux cannot write `system`, and that stays so. To replace the root over the
network, `system-update stage` (in the root's `/usr/sbin`, driven by
`init/flash --rootfs --ssh`) leaves three files in `durable`, under `update/`:
`rootfs.new`, `rootfs.old` (the root that runs, to go back to) and, last and
by a rename, `request`, two lines naming both by SHA-256.

The loader's boot command begins with `run update_apply`
(`loader/an7581_w1700k_sdr_env`). With a valid request in `durable` it:

- writes `rootfs.new` to the `rootfs` volume once its digest matches, reads the
  volume back, and saves `update_tried` in its environment;
- on a later boot that finds the request still there and `update_tried` set,
  takes the update for one that was never confirmed: writes `rootfs.old` back
  and saves `update_failed` instead, after which that image is left alone;
- puts `rootfs.old` back at once if the write of the new root does not read
  back;
- once the request is gone (`system-update confirm` or `cancel` removes it),
  erases its saved environment again.

The request is the one thing the loader acts on, so `system-update` removes it
first and has it written out before it removes the images: a power cut while a
confirmation is being forgotten leaves no request, whatever else it leaves,
and the confirmed root stays. For the same reason `cancel` does not forget a
root or loader that the loader has already written and nobody confirmed, and
`stage` does not stage another over it: with its request gone it would count as
settled, and with another staged over it, as the one to go back to. A restart
undoes it, as above, or `confirm` keeps it. And nothing is decided on a request
that could not be read: `durable` is opened for the read, waited for when
another program has it open, and a read that still fails ends the command.

An interrupted write is repeated by the next boot, since the note is saved only
after the read-back. The loader's environment is otherwise never saved, and
with `CONFIG_ENV_WRITEABLE_LIST` (loader patch 0008) the only variables a saved
copy can set are those two: the boot and update scripts are always the ones the
loader was built with. A request counts only by its content, not by the file
being there: a read of a missing file is not relied on to fail (this U-Boot's
UBIFS reader took the end of a directory for a match, loader patch 0009).
`tests/test_loader_update.py` runs the scripts as they are written, in a POSIX
shell with U-Boot's commands modelled.

The loader's FIT description carries `staged-update 1`; `system-update` reads
it from the `loader` partition and refuses to stage for a loader without it.

### Updating the loader without a console

Stock U-Boot's boot command reads 256 KiB at 0x600000 and boots it. It cannot
choose between copies or count attempts, and it is the last thing below us
that we do not control, so a loader that rewrote itself would have nothing to
fall back on. The megabyte for loaders is therefore two partitions. `loader`
is what stock boots, and it is outside the range the BMT layer lets the loader
write: only stock U-Boot, over the serial console, writes it. `loader-b` takes
a second loader, which the first one starts.

One build makes both images (`loader/build.py`): `w1700k-loader.itb` and
`w1700k-loader-b.itb` differ in two bytes of the built-in environment
(`loader_slot=a` or `b`, by which each knows which it is, and a boot delay of
five seconds or one) and in the FIT's description, by which the first
recognises a second loader. The boot command begins with `run loader_next`:

- In the first loader, a request in `durable` that names a loader
  (`loader_new=` and the file `update/loader.new`, left by
  `system-update stage-loader`) is checked against its digest and its kind,
  written to `loader-b`, read back, and noted as `loader_tried`. Then, request
  or not: if `loader-b` holds a second loader whose hashes verify, it is
  started with `bootm`; otherwise the first loader boots the system itself.
- A request still there at the next boot with `loader_tried` set was never
  confirmed: `loader-b` is erased and the image noted as `loader_failed`.
- The second loader, when it finds `loader_tried`, notes `loader_booted`,
  which is what `system-update confirm` asks for, together with the digest of
  what `loader-b` holds. It then applies a staged root as above and boots.

The three notes join the two of the root update in the saved environment's
short list, and are erased with it when no request is left. A request can
name a loader and a root at once (`init/flash --ssh`, `--bundle`): the first
loader installs the second, and the second writes the root. `init/flash
--loader` over the console erases `loader-b` after writing `loader`. The
first loader's description carries `second-loader 1` for `system-update`.
`tests/test_loader_update.py` runs all of it against the flash model; one of
its cases comes from a unit, where a property was looked up in an image of
which only the first page had been read.

### Which board a unit is

One set of images runs on the W1700K, the W1700K2 and the XR1710G, the same
design under another label ([`docs/boards/xr1710g.md`](../docs/boards/xr1710g.md)).
[`boards.py`](boards.py) has the boards and what each has of its own. Between
those it is one thing: the W1700K has a GPS receiver on line 43 of the pin
controller, and on the XR1710G that line is a port LED.

The same images run on Axon's W1701K too
([`docs/boards/w1701k.md`](../docs/boards/w1701k.md)), whose Ethernet is two
2.5 GbE ports on the SoC's SerDes. There the loader lets line 43 go, starts the
system with that board's device tree (the configuration `conf-w1701k` of the
same FIT, `bootconf`), and the system's management port is `eth2`
(`w1700k-network`, by the tree it was started with). The install tools reach
its U-Boot through `airoha-gdm4`.

- **The loader names the unit at every boot** (`board_id`, second in
  `bootcmd`): it reads the first page of `calibration`, takes
  `serial_number` from the factory identity there and nothing else, and goes by
  how the serial begins. `XR1710G…` is `xr1710g`, `W1700K…` is `w1700k`,
  `W1701K…` is `w1701k`, and anything else, or an identity it cannot read, is `unknown`.
- **Nothing on the unit can change the answer**: `calibration` is read-only to
  the loader and to Linux, and nothing is stored anywhere else.
- **The system is told** in the device tree, `/chosen/w1700k,board`, and on the
  kernel command line, `w1700k.board=`. A root under a loader from before this
  finds neither, and is on a W1700K.
- **The loader starts the system a stage of `bootm` at a time** (`system_start`,
  last in `bootcmd`), so that between loading the device tree and handing it
  over it can add the name to it (`board_pass`).
- **`gps_off` still comes first, on every board**, because a unit that cannot
  be named has to be taken for one with a receiver. On an XR1710G that lights
  the LED for a moment; `board_id` then drives the line high again.

### The GPS receiver

The W1700K carries an Airoha AG3352 GNSS receiver, which the stock firmware
used to report where the unit is for 6 GHz power control. Nothing of ours
uses it, and it is off unless the unit's owner turns it on.

- **Its power** is line 43 of the pin controller, high for on. The board pulls
  the line high, so left alone the receiver runs from power-on and sends a
  position every second, whether or not anything listens.
- **The loader switches it off** at the start of every boot, before a second
  loader is started or any root runs (`gps_off`, first in `bootcmd`): it makes
  line 43 an output and then sets it low, in that order, since a level written
  to a line that is not yet an output is lost on this chip. So every root has
  the receiver off without having to remember to.
- **An owner's switch that stays** turns it on: `gps/switch` in durable
  storage, which the loader reads after it has switched the receiver off
  (`gps_pass`) and, where it says `gps_keep=on` on a unit it has named a
  W1700K, drives the line high again. It tells Linux which it did,
  `w1700k.gps=on` or `off` on the kernel command line.
- **`w1700k-gps status`, `on` and `off`**, in the root: `status` says whether
  it runs now (`gps=`), what start-up does (`start=`) and whether its port is
  there (`port=`); `on` and `off` drive the same line (`w1700k-gps-line`) and
  last until the unit next starts, and with `--keep` write the switch too. On
  a board the loader names as one without a receiver (the XR1710G) it does
  nothing, and says so. A unit whose loader is older than this reads no
  switch: its receiver is off at every start-up whatever is kept.
- **Its port** is the SoC's high-speed UART (`serial@1fbe1000`, pin group
  `hsuart`, `/dev/ttyS2`). It is disabled in the device tree as built, as the
  radio's is, and the loader enables it in the tree it hands over
  (`gps_give`, in `system_start`) at a boot where the owner's switch says on,
  and at no other: hearing the receiver takes `w1700k-gps on --keep` and a
  restart.
- **`w1700k-gps link`** is that port on standard input and output, byte for
  byte (`w1700k-port-link`), for a host to run over ssh; the host's
  `w1700k gps check` and `w1700k gps pty` are built on it
  ([`host/w1700k`](../host/w1700k/README.md#the-gps-receiver)), and the pty is
  what gpsd, pygpsclient or any program that reads a serial GPS opens. The
  port is 8N1 without flow control at 921600 baud, the receiver's speed, or
  at 115200, 230400 or 460800 for a receiver its owner has told to use
  another.
- **Where a unit is stays with its owner.** Nothing on the unit reads what the
  receiver says, stores it or uses it, and it leaves the unit only through
  the owner's own ssh session. It is not a trust input: nothing a unit
  accepts is judged by GPS time or place.

Seen on a unit (hardware 2.1): the receiver sends NMEA 0183 at 921600 baud,
as the stock firmware's settings say (GGA, GLL, GSA, GSV for four
constellations, RMC, VTG, ZDA, GST and Airoha's own EPE and `PAIR` lines), a
position a second, a 3D fix indoors about a minute after a restart, its
time equal to the host's to the second. Asked for 460800 or 230400 the port
reads nothing that is a sentence. Stock's line 14 ("notify") is not driven.

#### The speed of these two ports

The kernel's driver for the Airoha UARTs, as OpenWrt carries it, did not give
either port the speed it was asked for, and our patch 0015 is what makes the
speeds above true:

- **The second UART** (the radio's) ran at half of 230400 and a quarter of
  115200, and was right only at 460800. The driver sets the port's own speed
  registers with the 16550's divisor latch at 1, and the generic 8250 code
  then wrote the latch again with a divisor worked out from the port's
  nominal clock. On these ports the latch now stays at 1.
- **The high-speed UART** (the receiver's) ran at twice what was asked: its
  divider has twice the clock of the others'. The board's tree names it by
  its own compatible (`airoha,an7581-hsuart`) and the driver halves for it.

Both are what the driver proposed for mainline Linux does. Measured on a unit
with the patch, by timing transmissions of two lengths: 115200, 230400 and
460800 on the radio's port and 115200, 460800 and 921600 on the receiver's
each come out within 1 % of what was asked, which is what the timing
resolves; the radio's factory firmware answers when 115200 is asked for and
at no other speed, and the receiver is read at 921600 and at no other.

### The low-power radio

Beside its Wi-Fi radios the W1700K carries a Silicon Labs EFR32MG21 (marked
`MG21 A010HI`: 512 kB of flash, a 10 dBm transmitter), a 2.4 GHz chip for
Bluetooth LE and IEEE 802.15.4 (Zigbee, Thread) with a printed antenna of its
own. The stock firmware holds settings for it and no program that uses it.
Nothing of ours uses it either, and it is held in reset.

- **Its reset** is line 24 of the pin controller, low for reset, and the chip
  pulls the line high itself: left alone it starts its firmware at power-on.
  No power switch for it is known, so off is reset.
- **The loader holds it** at the start of every boot, as soon as it has named
  the board and before a second loader is started or any root runs
  (`efr32_off`, after `board_id` in `bootcmd`): line 24 an output, then low, in
  that order, as for the GPS receiver.
- **Only on a W1700K.** The XR1710G has no such chip, and what its line 24 does
  is not known; a unit the loader cannot name may be one. On any board not
  named `w1700k` the loader leaves the line alone and says nothing of a radio,
  and `w1700k-efr32` does nothing and says so. (The chip does nothing unasked,
  so a W1700K that cannot be named loses little by it; the GPS receiver, which
  tells where the unit is from power-on, is treated the other way.)
- **An owner's switch that stays** lets it run: `efr32/switch` in durable
  storage, which the loader reads after it has held the line (`efr32_pass`)
  and, where it says `efr32_keep=on`, lets the line go again. It tells Linux
  which it did, `w1700k.efr32=on` or `off` on the kernel command line.
- **`w1700k-efr32 status`, `on` and `off`**, in the root: `status` says whether
  it runs now and what start-up does; `on` and `off` last until the unit next
  starts, and with `--keep` write the switch too. `on` does not drive the
  line: it makes it an input again and the chip's pull-up ends the reset. A
  unit whose loader is older than this holds nothing (`start=unheld`): its
  radio runs from power-on until `off` is said.
- **Its port** is the SoC's second UART (`serial@1fbf0300`, pin group `uart2`,
  `/dev/ttyS1`). It is disabled in the device tree as built, so by default its
  pads stay plain GPIO and no program can talk to the radio. The loader
  enables it in the tree it hands over (`efr32_give`, in `system_start`) at a
  boot where the owner's switch says on, and at no other: talking to the radio
  takes `w1700k-efr32 on --keep` and a restart. `status` says `port=on` then.
- **`w1700k-efr32 link`** is that port on standard input and output, byte for
  byte (`w1700k-port-link`), for a host to run over ssh; the host's
  `w1700k efr32 identify` and `w1700k efr32 pty` are built on it
  ([`host/w1700k`](../host/w1700k/README.md#the-low-power-radio)). The port is
  8N1 without flow control at 115200 baud, the factory firmware's speed, or at
  230400 or 460800 ([the speed of these two
  ports](#the-speed-of-these-two-ports)). Nothing on the unit speaks the
  radio's protocol, and nothing here changes its firmware.

Seen on a unit (hardware 2.1), first with the port enabled in a build made for
the purpose and booted from RAM: the chip runs a Silicon Labs Bluetooth
co-processor (BGAPI, stack 6.2.0 build 212) at 115200 baud; it says nothing until spoken
to, answers `system_hello`, and announces itself after every reset, which is
how line 24 is known to be its reset. With line 25 held low across a reset it
starts its bootloader instead (Gecko bootloader 2.3.2), so line 25 is the
bootloader's and is never driven here. The loader's step, run by hand at its
prompt, left the chip silent through the kernel's start until `on`. A
Bluetooth sniffer beside the unit heard no advertiser that was there only
while the chip ran (four rounds of it held and running): left to itself the
factory firmware does not advertise.
What comes next is in [the roadmap](../docs/roadmap.md).

### The paperclip key's slot

The reset button (line 0 of the pin controller, low when pressed; not in the
device tree, taken through the GPIO character device) changes one slot for a
login key: `init/README.md`, "The paperclip key". The slot is the file
`key/slot` in `durable`, in the form the loader imports:

```
key_line=ssh-ed25519:AAAA...
key_on=1
```

- `w1700k-key`, started from `inittab` by `w1700k-keyslot serve` and started
  again if it ends, watches the button. `w1700k-keyslot program`, `toggle` and
  `purge` change the file, each inside one `durable-run`: the only times Linux
  opens `durable` for it.
- The loader reads it at every boot (`key_pass`, after `update_apply`, with a
  read-only attach of its own) and adds to the kernel command line
  `w1700k.keyslot=on`, `off` or `empty`, and with `on` the key,
  `w1700k.key=TYPE:BASE64`. Nothing of it is saved in the loader's environment.
- `w1700k-keyslot boot`, from `rcS` before the ssh server starts, writes
  root's `authorized_keys` in the RAM overlay: the key built into the root
  (read from the SquashFS below the overlay), and the slot's key if it is on.
  A command line without `w1700k.keyslot=` is a loader that does not know of
  the slot (`persist=0` in `w1700k-keyslot status`).

A key is one word everywhere on that way: its type and base64 body joined by a
colon, checked by `w1700k-key` when it arrives (the body must be base64 and
begin with the type it names) and again by shape wherever it is read, so that
nothing in it is more than a word to a shell, the loader or the kernel.
`tests/test_paperclip.py` runs the service with presses from a FIFO, the
slot's program over a directory, and both through the loader's model across a
reboot.

## Checks in the build

The build stops when an output is wrong rather than leaving it for the unit to
find: requested kernel options that Kconfig dropped, a device tree whose
devices, 10 GbE wiring, reserved memory or partitions differ from the design,
OpenWrt's `mtk_bmt` linked into a kernel or loader (it rewrites vendor tables it
fails to parse), any NAND write path or the BMT write engine linked into the
dumper, `bmtdetach` (untranslated access) in any stage that can write, a
restorer without its write path, a U-Boot runtime that would overlap its
staging area, or an image that does not fit its partition or volume. `make check` runs the unit tests, including the BMT layer
compiled for the host, every harness once per NAND part.
