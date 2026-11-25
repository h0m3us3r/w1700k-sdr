# SPDX-License-Identifier: MIT
"""Which of U-Boot's Ethernet devices a transfer goes by.

Our U-Boots have three: the SoC's switch (`airoha-gdm1`) and its two SerDes ports. A board's
ports are on one or the other (platform/boards.py: `uboot_port`), a SerDes port is only brought
up once it is the active device, and U-Boot starts with the switch active. So before a
transfer the board's device is made the active one, and U-Boot is told not to go round the
others when a transfer fails: on a board that sends through its switch that would bring its
SerDes up, behind PHYs set for another mode.

The dumper and the restorer are told the board by its serial, which they have just read; the
loader names the unit itself (`board_id`, as at every boot), and is asked.
"""
import re

from . import config        # noqa: F401  puts platform/ on the path
import boards               # noqa: E402

NAMED = re.compile(r'^board=([a-z0-9]+)\s*$', re.M)


def use(console, device):
    console.must_run(f'setenv ethact {device}; setenv ethrotate no', limit=20)
    return device


def for_serial(console, serial):
    """At the dumper or the restorer: the device of the board `serial` is of; the switch's for a
    serial that could not be read or names no board here."""
    return use(console, boards.uboot_port(boards.for_serial(serial or '')))


def named_by_loader(console):
    """At the loader's prompt: the loader's name for this unit. A loader from before boards were
    told apart has no `board_id` and names nothing: `unknown`."""
    console.run('run board_id', limit=30)
    text, _ = console.run('echo board=${board}', limit=20)
    found = NAMED.search(text.replace('\r', ''))
    return found.group(1) if found else boards.UNKNOWN


def at_loader(console):
    """At the loader's prompt: the device of the board the loader names this unit; the switch's
    for a unit it does not name."""
    return use(console, boards.uboot_port(named_by_loader(console)))


def fit_config(console):
    """At the loader's prompt: the FIT configuration the loader would start this unit's system
    with, the board's own device tree (platform/boards.py)."""
    return boards.fit_config(named_by_loader(console))
