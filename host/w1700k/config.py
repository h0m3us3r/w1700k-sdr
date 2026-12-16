# SPDX-License-Identifier: MIT
"""Host configuration: ~/.config/w1700k/config.json (or $W1700K_CONFIG). Every key is optional.

    {"unit": {"host": "192.168.1.1", "user": "root", "ssh_key": null,
              "bin_dir": "/usr/sbin", "module": "/lib/modules/w1700k_sdr.ko"},
     "eeprom": "~/.config/w1700k/eeprom.bin",
     "firmware_dir": "<repo>/firmware/build",
     "unknown_rom": false,
     "raw_access": false,
     "mt7975": "none",
     "export": {"interface": "eth1", "src_ip": "10.77.0.1", "dst_ip": "10.77.0.10",
                "dst_mac": null, "port": 7700, "ports": 8, "link_mbps": null, "packing": null,
                "piece": null, "second": null, "service": "/w1700k-stream"}}

unit.bin_dir and unit.module point at the installed clients and driver (production rootfs);
after `w1700k push` set them to /tmp/w1700k and /tmp/w1700k/w1700k_sdr.ko. export.dst_mac null
means the MAC of the local interface that holds dst_ip. export.link_mbps caps what a stream may
put on the link, in Mbit/s, below the unit port's negotiated speed (a USB adapter that carries less
than its Ethernet side links at); null: the negotiated speed. export.packing ("raw", "half",
"full", "split", "split16", or "16", "14", "8", "7" bits per I/Q pair) sets every stream's packing by hand; null:
chosen from the sample rate and the link. export.piece sends each slice as datagrams of at most
that many of its bytes (1456 fits a 1500-byte MTU) for a path without jumbo frames; null: one
datagram per slice. export.second is a second path, another port of the unit and another address
of the host, {"interface", "src_ip", "dst_ip"} and optionally "dst_mac" and "link_mbps" as above
(the port numbers are export's): a stream that one path does not carry leaves by both, the driver's
export sharing it by the two links and the unit's senders taking the paths in turn (they only where
the second dst_ip is in the /24 of its src_ip, since they go by the unit's routing table); not with
export.piece. null: one path. export.service names w1700k-stream's shared memory on this host, which
is told how many channels a stream has before it starts; null where the stream goes to another
host. unknown_rom true loads our firmware onto a radio whose boot ROM is not the one
it is written for (radio.py: a load reads the ROM first and refuses any other): for studying a new
hardware revision, and at that radio's risk. raw_access true unlocks our WM after every load
(wm.py): its guard then no longer keeps raw programs and calls from the registers that could make
the radio transmit, program an eFuse or wedge a die. For development. mt7975 is how far a load
brings up a W1701K's 2.4 GHz die, an MT7975 (BRINGUP's argument, wm.RADIO_MT7975): "none" (the
default, and what null means) leaves it alone and band 0 off on that board, as before; "on" brings
band 0 up on it; "top" and "init" go part of the way and leave band 0 off, for the bench. Any but
"none" is refused by the bring-up of a board without an MT7975 (a W1700K's, an XR1710G's), and the
load fails. EXPERIMENTAL.
"""
import ipaddress
import json
import os
import re
import subprocess
from dataclasses import dataclass, field, fields, replace
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
DEFAULT_PATH = Path('~/.config/w1700k/config.json')
ENV_PATH = 'W1700K_CONFIG'


# raw, half, full: the radio's lossless schedules (firmware/stream/blob.py; stream.PACKED_SHARE has
# each one's share). 16, 14, 8, 7: bits per I/Q pair, requantised on the unit (stream.REDUCED).
# split: 14 bits per pair at 320 Msps, half the chunks reduced by the radio and half by the unit.
# split16: the same at 16 bits per pair, for a link faster than 5 Gbit/s; only by hand.
PACKINGS = ('raw', 'half', 'full', 'split', 'split16', '16', '14', '8', '7')
# The stages of a W1701K's MT7975 a load may ask for, in order (wm.RADIO_MT7975, radio_cmd.h
# RADIO_MT7975_*): none, then each one's steps added to the last's; band 0 is up from "on".
MT7975_STAGES = ('none', 'top', 'init', 'on')


class ConfigError(ValueError):
    pass


@dataclass(frozen=True)
class UnitConfig:
    host: str = '192.168.1.1'
    user: str = 'root'
    ssh_key: str | None = None
    known_hosts: str | None = None    # the unit's host key (init/provision writes one); default: ssh's own
    bin_dir: str = '/usr/sbin'
    module: str = '/lib/modules/w1700k_sdr.ko'


@dataclass(frozen=True)
class ExportPath:
    """A second path for a stream that one does not carry: another port of the unit, another
    address of the host. interface, src_ip and dst_ip are needed."""
    interface: str = ''
    src_ip: str = ''
    dst_ip: str = ''
    dst_mac: str | None = None        # None: the MAC of the local interface that holds dst_ip
    link_mbps: int | None = None      # None: the unit port's negotiated speed


@dataclass(frozen=True)
class ExportConfig:
    interface: str = 'eth1'
    src_ip: str = '10.77.0.1'
    dst_ip: str = '10.77.0.10'
    dst_mac: str | None = None
    port: int = 7700
    ports: int = 8
    link_mbps: int | None = None      # None: the unit port's negotiated speed
    packing: str | None = None        # None: chosen from the sample rate and the link
    piece: int | None = None          # None: a slice per datagram; else at most this many of its bytes
    second: ExportPath | None = None  # None: every stream leaves by this path alone
    service: str | None = '/w1700k-stream'   # w1700k-stream's shared memory on this host; None: none here

    def paths(self):
        """This path as an ExportPath, and the second if there is one."""
        first = ExportPath(self.interface, self.src_ip, self.dst_ip, self.dst_mac, self.link_mbps)
        return [first] + ([self.second] if self.second else [])


@dataclass(frozen=True)
class Config:
    unit: UnitConfig = field(default_factory=UnitConfig)
    eeprom: Path | None = None        # None: see eeprom_path()
    firmware_dir: Path = REPO / 'firmware' / 'build'
    unknown_rom: bool = False         # load onto a radio whose ROM the firmware is not written for
    raw_access: bool = False          # unlock our WM after a load: raw programs and calls reach anything
    mt7975: str = 'none'              # how far a load brings up a W1701K's MT7975 (MT7975_STAGES)
    export: ExportConfig = field(default_factory=ExportConfig)


def _section(cls, values, name):
    if not isinstance(values, dict):
        raise ConfigError(f'{name}: expected an object')
    known = {f.name: f.type for f in fields(cls)}
    unknown = sorted(set(values) - set(known))
    if unknown:
        raise ConfigError(f'{name}: unknown keys {unknown}')
    out = cls()
    for key, value in values.items():
        default = getattr(out, key)
        if value is not None and default is not None and not isinstance(value, type(default)):
            raise ConfigError(f'{name}.{key}: expected {type(default).__name__}')
        out = replace(out, **{key: value})
    return out


def parse(data):
    """A Config from the decoded JSON object, validated."""
    if not isinstance(data, dict):
        raise ConfigError('the configuration must be a JSON object')
    unknown = sorted(set(data) - {'unit', 'eeprom', 'firmware_dir', 'unknown_rom', 'raw_access', 'mt7975', 'export'})
    if unknown:
        raise ConfigError(f'unknown keys {unknown}')
    config = Config()
    if 'unit' in data:
        config = replace(config, unit=_section(UnitConfig, data['unit'], 'unit'))
    if 'export' in data:
        export = _section(ExportConfig, data['export'], 'export')
        if export.second is not None:
            export = replace(export, second=_section(ExportPath, export.second, 'export.second'))
        config = replace(config, export=export)
    for key in ('unknown_rom', 'raw_access'):
        if key in data:
            if not isinstance(data[key], bool):
                raise ConfigError(f'{key}: expected true or false')
            config = replace(config, **{key: data[key]})
    if 'mt7975' in data:
        stage = 'none' if data['mt7975'] is None else data['mt7975']
        if not isinstance(stage, str) or stage not in MT7975_STAGES:
            raise ConfigError(f'mt7975: one of {", ".join(MT7975_STAGES)} (how far a load brings up a W1701K\'s '
                              f'2.4 GHz die, an MT7975; "on" brings band 0 up), or left out; not {stage!r}')
        config = replace(config, mt7975=stage)
    for key in ('eeprom', 'firmware_dir'):
        if key in data:
            if not isinstance(data[key], str):
                raise ConfigError(f'{key}: expected a path string')
            config = replace(config, **{key: Path(data[key]).expanduser()})
    _validate(config)
    return config


def _validate_path(path, name):
    """A path's addresses, MAC and link cap (`name`: where it stands in the configuration)."""
    for key in ('src_ip', 'dst_ip'):
        try:
            ipaddress.IPv4Address(getattr(path, key))
        except ValueError:
            raise ConfigError(f'{name}.{key}: not an IPv4 address')
    if path.dst_mac is not None and (not isinstance(path.dst_mac, str) or
                                     not re.fullmatch(r'([0-9a-f]{2}:){5}[0-9a-f]{2}', path.dst_mac.lower())):
        raise ConfigError(f'{name}.dst_mac: expected xx:xx:xx:xx:xx:xx')
    if path.link_mbps is not None and (isinstance(path.link_mbps, bool) or not isinstance(path.link_mbps, int)
                                       or path.link_mbps < 1):
        raise ConfigError(f'{name}.link_mbps: expected Mbit/s, a positive integer')


def _validate(config):
    export = config.export
    _validate_path(export, 'export')
    if export.second is not None:
        second = export.second
        if not (second.interface and second.src_ip and second.dst_ip):
            raise ConfigError('export.second: interface, src_ip and dst_ip are needed')
        if second.interface == export.interface:
            raise ConfigError(f'export.second.interface: another port of the unit than export.interface '
                              f'({export.interface})')
        _validate_path(second, 'export.second')
    if not 1 <= export.port <= 65535 - export.ports or not 1 <= export.ports <= 256:
        raise ConfigError('export.port/ports out of range')
    if export.packing is not None and export.packing not in PACKINGS:
        raise ConfigError(f'export.packing: one of {", ".join(PACKINGS)}, or null for automatic')
    if export.piece is not None and (isinstance(export.piece, bool) or not isinstance(export.piece, int)
                                     or not 256 <= export.piece <= 8192):
        raise ConfigError('export.piece: bytes of a slice per datagram, 256..8192 (1456 fits a 1500-byte MTU), '
                          'or null for whole slices')
    if not config.unit.bin_dir.startswith('/') or not config.unit.module.startswith('/'):
        raise ConfigError('unit.bin_dir and unit.module must be absolute unit paths')


def load(path=None):
    """The configuration from `path`, $W1700K_CONFIG or the default location; defaults if absent."""
    path = Path(path or os.environ.get(ENV_PATH) or DEFAULT_PATH).expanduser()
    if not path.is_file():
        return Config()
    try:
        data = json.loads(path.read_text())
    except ValueError as exc:
        raise ConfigError(f'{path}: {exc}')
    try:
        return parse(data)
    except ConfigError as exc:
        raise ConfigError(f'{path}: {exc}')


def local_link_for(ip):
    """The local interface holding `ip` (iproute2 JSON), where the export is sent: its name, MAC
    and MTU."""
    try:
        out = subprocess.run(['ip', '-j', '-4', 'addr', 'show'], capture_output=True, text=True, check=True,
                             stdin=subprocess.DEVNULL).stdout
        interfaces = json.loads(out)
    except (OSError, subprocess.CalledProcessError, ValueError) as exc:
        raise ConfigError(f'cannot list local addresses ({exc}); set export.dst_mac')
    for interface in interfaces:
        if any(a.get('local') == ip for a in interface.get('addr_info', [])):
            try:
                name = interface['ifname']
                return (name, Path('/sys/class/net', name, 'address').read_text().strip().lower(),
                        int(Path('/sys/class/net', name, 'mtu').read_text()))
            except (KeyError, OSError, ValueError) as exc:
                raise ConfigError(f'cannot read the MAC and MTU of the interface holding {ip}: {exc}')
    raise ConfigError(f'no local interface holds {ip}; configure it or set export.dst_mac')


def local_mac_for(ip):
    return local_link_for(ip)[1]


DATA_DIR = Path(os.environ.get('XDG_DATA_HOME', '~/.local/share')).expanduser() / 'w1700k'
USER_EEPROM = Path('~/.config/w1700k/eeprom.bin').expanduser()


def eeprom_path(config):
    """The calibration EEPROM file the user named: `eeprom` if set, else
    ~/.config/w1700k/eeprom.bin; None without either, when the unit's own copy is used."""
    if config.eeprom:
        return config.eeprom
    if USER_EEPROM.is_file():
        return USER_EEPROM
    return None


def saved_eeprom():
    """The copy init/install saved, for a unit that cannot give its own: only when exactly one
    unit has one, since nothing here says which unit is at the other end."""
    found = sorted(DATA_DIR.glob('units/*/eeprom.bin'))
    if len(found) == 1:
        return found[0]
    where = 'several units have a saved one; set "eeprom"' if found else 'run init/install or init/eeprom'
    raise ConfigError(f'no calibration EEPROM: the unit gave none, and {where} (see host/w1700k/README.md)')
