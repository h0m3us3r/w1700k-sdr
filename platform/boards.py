# SPDX-License-Identifier: MIT
"""The boards one set of images runs on, and how a unit is told which it is.

Gemtek's W1700K (with the W1700K2) and its XR1710G are one design: the same
AN7581 and MT7996 on the same wiring, flash layout and stock bootloader
(docs/boards/xr1710g.md has what was measured). Every image is the same for both.
The one thing that depends on the board is done when the unit starts:

  The loader reads the serial number from the unit's factory identity, in the
  `calibration` partition, which neither it nor Linux can write. The serial
  begins with the maker's name for the board (`board_id` in the loader's
  environment), and that name goes to the system in the device tree,
  `/chosen/w1700k,board`, and on the kernel command line, `w1700k.board=`.

  The W1700K's GPS receiver is powered through GPIO 43, and the loader drives
  that line low before anything else (`gps_off`), on every board, since a board
  it cannot name must be taken for one with a receiver. On the XR1710G, where
  the line is a port LED that lights when low, it then puts the LED out again.

  The W1700K's low-power radio (Bluetooth LE, Zigbee/Thread) is held in reset
  through GPIO 24 (`efr32_off`), and only on a unit the loader has named a
  W1700K: the chip does nothing unasked, so a board that cannot be named loses
  nothing by being left alone, and a line whose use is not known is not driven.

Axon's W1701K is the same platform with other Ethernet (docs/boards/w1701k.md):
two 2.5 GbE ports on the SoC's SerDes and none on its switch, no GPS receiver
and no low-power radio. The same images run on it, and two things depend on it:

  Line 43 is not this board's to drive: under stock U-Boot it is an input that
  reads high, held there by something that is not known. The loader, which has
  driven it low before it could name the unit, makes it an input again as soon
  as it has.

  U-Boot reaches a host through `airoha-gdm4` there, the SerDes port whose PHY
  stock U-Boot has started, and through `airoha-gdm1`, the switch, on the other
  boards (`uboot_port`; the install tools make it the active device).

  Its device tree is its own (the two ports are EN8811H PHYs at 2500base-x), in
  the same FITs as the W1700K's: the loader starts the system by the
  configuration `conf-w1701k` there, and by `conf-sdr` on every other board
  (`fit_config`).

  Under our system its management port is `eth2`, the port U-Boot uses, where
  the others have `lan3` on the switch; the unit's network script goes by the
  device tree it was started with (`tree`, `mgmt_if`).

A unit whose identity cannot be read, or whose serial begins with none of these names,
is `unknown` and is treated as a W1700K for the GPS receiver (and left alone for
the low-power radio). A serial does not tell a W1700K from a
W1700K2 (one of each kind has been seen, and a W1700K2's begins "W1700K2" as a
W1700K's made in the 2020s would); the kernel tells them by their parts.

This table is what the loader's environment, w1700k-gps-line, w1700k-efr32-line and the tests
are held to.
"""
from dataclasses import dataclass


@dataclass(frozen=True)
class Board:
    key: str                # the name the loader gives it
    name: str               # as the maker labels it
    serial_prefix: str      # how its units' serial numbers begin
    # The pin-controller line that powers its GPS receiver; None on a board
    # without one, where the loader must undo what `gps_off` did to line 43.
    gps_line: 'int | None'
    # The pin-controller line that is the reset of its low-power radio (an EFR32MG21: Bluetooth
    # LE, Zigbee/Thread), which the loader holds low unless the owner's switch says on; None on
    # a board without that chip, where the line is left alone.
    efr32_reset_line: 'int | None'
    # What the loader leaves line 43 as once it has named the unit: 'low', still driven low
    # (the receiver's power, off); 'high', driven high (a port LED, out); 'input', let go.
    line_43: str = 'low'
    # The U-Boot Ethernet device a transfer goes by on this board.
    uboot_port: str = 'airoha-gdm1'
    # The configuration of the system and recovery FITs it is started with: the kernel and
    # root are every board's, the device tree is the board's (platform/images.py).
    fit_config: str = 'conf-sdr'
    # How that device tree names the board (the first of its `compatible`), and the interface
    # that is its management port under our system: w1700k-network goes by the first to the
    # second. The IQ export port is eth1 on every board.
    tree: str = 'gemtek,w1700k-sdr'
    mgmt_if: str = 'lan3'


W1700K = Board('w1700k', 'W1700K', 'W1700K', gps_line=43, efr32_reset_line=24)
# GPIO 43 is the green LED of a 1 GbE port here, lit when low [measured on a unit:
# stock's device tree and its kernel's GPIO table].
# No such chip on the board [photo], and what GPIO 24 does there is not known.
XR1710G = Board('xr1710g', 'XR1710G', 'XR1710G', gps_line=None, efr32_reset_line=None, line_43='high')
# Line 43 is an input that reads high under stock U-Boot, and its two Ethernet ports are on the
# SerDes [measured on a unit: the GPIO registers at stock's prompt, and a transfer by each port].
W1701K = Board('w1701k', 'W1701K', 'W1701K', gps_line=None, efr32_reset_line=None, line_43='input',
               uboot_port='airoha-gdm4', fit_config='conf-w1701k', tree='axon,w1701k-sdr', mgmt_if='eth2')
ALL = (W1700K, XR1710G, W1701K)
UNKNOWN = 'unknown'


def named(key):
    """The board of that name, or None: `unknown`, and a name from a loader that knows more boards."""
    return next((board for board in ALL if board.key == key), None)


def uboot_port(key):
    """The U-Boot Ethernet device for a unit the loader named `key`; the switch's for one it could not."""
    board = named(key)
    return board.uboot_port if board else Board.uboot_port


def fit_config(key):
    """The FIT configuration for a unit the loader named `key`; the W1700K's for one it could not."""
    board = named(key)
    return board.fit_config if board else Board.fit_config


def for_serial(serial):
    """The name the loader gives a unit with this serial: a board's key, or UNKNOWN. As the
    loader compares: longer than the prefix and beginning with it."""
    for board in ALL:
        if serial.startswith(board.serial_prefix) and len(serial) > len(board.serial_prefix):
            return board.key
    return UNKNOWN
