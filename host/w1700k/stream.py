# SPDX-License-Identifier: MIT
"""Start and stop the IQ stream: ICAP0 ring capture published by our WM's producer, received by
mt7996-stream into the SoC's DMA ring and exported over 10 GbE.

Start: one STREAM command to our WM (wm.py): it arms the capture route and ICAP0, starts the WA
for packing, and runs the producer it carries, which waits for the go word. mt7996-stream then
writes the go word and pumps until signalled; whatever ends the pump, it writes the stop word,
so the producer always winds down. The stream runs detached on the unit.

Stop: SIGINT to mt7996-stream; the pump writes the stop word and drains, the producer drains TX0,
stops ICAP and writes its results; our WM releases the route and acknowledges the command, and
the host reads the results through it. Streams start and stop without a reload.
"""
import json
import re
import shlex
import struct
import time
from dataclasses import dataclass

from . import wm as wm_mod
from .unit import DEVICE

# firmware/stream/layout.h
PRODUCER_RETURN_SECONDS = 6.0     # the producer's hold after a WA run (layout.h HOLD_CYCLES) plus margin
DONE_AT = 0x0090F000
DONE_MAGIC = 0x50524F42
GO_ADDR, GO_MAGIC, STOP_MAGIC = 0x0090F008, 0x474F474F, 0x504F5453

STREAM_SECONDS = 604800           # the pump's own limit (7 days); a stream normally ends by stop
IDLE_MS = 300                     # the pump ends once data has stopped arriving this long
DRAIN_MS = 3000
IP_UDP = 28                       # IPv4 and UDP headers, within the MTU
HEADERS = IP_UDP + 16             # and the export header: a datagram's bytes beyond its slice
MIN_MTU = 8192 + HEADERS          # one 8 KiB slice per datagram
# A datagram on the wire beyond its slice: the export header (16), UDP (8), IPv4 (20), Ethernet (14),
# FCS (4), preamble (8) and the inter-frame gap (12).
WIRE_OVERHEAD = 82
PACKED_CHUNK = 7168               # a chunk packed to 28 bits per sample pair (iq_format.h)
# The share of chunks each packing schedule packs (firmware/stream/blob.py PACKINGS).
PACKED_SHARE = {'raw': 0.0, 'half': 0.5, 'full': 1.0, 'split': 0.625, 'split16': 0.6875}
# The reduced formats (include/hw/mt7996/iq_reduce.h): bits per I/Q pair, and a slice's bytes. The
# firmware streams raw; the unit's SoC requantises each slice with one scale (mt7996-stream --send).
# That reads every sample through the SoC's memory bus, which carries 1.0 GB/s of it beside the
# capture (measured: one core 0.60, two 1.0, three 0.93): 160 Msps (0.64 GB/s), not 320 (1.28).
REDUCED_MAX_RATE = 160_000_000
# Datagrams a second the senders may be asked for. Every rate from 80 to 239 thousand was clean in
# 20-second runs with the packets counted at the unit's port, and 200 and 239 thousand in
# two-minute soaks (24 and 29 million datagrams). But five runs in a row at 235 thousand once lost
# 0.1-0.2 % inside the unit, after its send calls had succeeded, and the cause was not found: the
# limit stays below the only rate that has ever lost any.
SENDER_MAX_DATAGRAMS = 200_000
# The split packing: at 320 Msps the radio's own cores reduce every other chunk to 14 bits
# (firmware/stream/reduce14.S, 3588 bytes, sent zero-copy by the driver's export) and the unit's
# senders reduce the raw chunks between (the '14' format). Neither can do all of a 320 Msps stream.
SPLIT = 'split'
RADIO14_CHUNK = 3588
SENDERS = 2                       # two sender threads read more between them than three (the bus again)
REDUCED = {'16': 16, '14': 14, '8': 8, '7': 7}
REDUCED_CHUNK = {'16': 4096, '14': 3584, '8': 2048, '7': 1792}
# The same at 16 bits: the radio's chunks at 8 bits of I and of Q (reduce16.S, RADIO16_CHUNK bytes),
# 11 of every 16, the senders' in the '16' format. 5.2 Gbit/s on the wire, which a 5 Gbit/s link does
# not carry: it is chosen by hand (export.packing, --packing), where the link or the two paths do.
SPLIT16 = 'split16'
RADIO16_CHUNK = 4100
# Each split packing: the senders' format, and the bytes of each chunk the radio reduces.
SPLITS = {SPLIT: ('14', RADIO14_CHUNK), SPLIT16: ('16', RADIO16_CHUNK)}
PIECE_RANGE = (256, 8192)         # mt7996-stream --piece
EXPORT_CPU, PUMP_CPU = 2, 3       # the export worker and the pump each busy-poll one CPU
# The export by two ports (include/uapi/w1700k_sdr.h EXPORT_PLAN): the driver's capability, and the
# share of each path's link it gives that path's datagrams (W1700K_SDR_EXPORT_LINK_PERCENT).
CAP_EXPORT_PLAN = 1 << 11
EXPORT_LINK = 0.97
LINK_MBPS_MAX = 100_000           # the most --link takes (W1700K_SDR_EXPORT_LINK_MAX)

REFUSAL_SECONDS = 0.05            # by when our WM has acknowledged a STREAM it refuses
OUT_FILE = '/tmp/w1700k-stream.json'
DONE_FILE = '/tmp/w1700k-stream.done'

STATUS = {-1: 'no result page', 0: 'not reached', 2: 'go word never came', 3: 'overrun', 4: 'TX0 busy at start',
          5: 'firmware ring adapter out of step', 6: 'TX0 did not drain', 7: 'stopped',
          8: 'WA did not start', 9: 'WA did not exit', 10: 'WA dispatch not at rest'}
RES32 = ('status', 'cpu_end', 'tx_dma_end', 'cr9_end', 'cr0_end', 'sent_after', 'done_after', 'err_status',
         'go_wait_cycles', 'first_cr9', 'wa_status', 'pack_max_cycles', 'max_lag', 'wa_pack_max', 'wa_sp', 'wa_ra',
         'wa_exit_cycles', 'ctl_served', 'ctl_slice_max', 'ctl_slice_limit')
RES64 = ('chunks', 'cycles', 'written', 'credit_waits', 'wa_waits', 'wm_waits', 'wm_packs', 'wm_pack_cycles',
         'wa_packs', 'wa_pack_cycles', 'wa_idle')
RESULT_WORDS = 4 + len(RES32) + 2 * len(RES64)   # the result page from DONE_AT
CORE_HZ = 720e6
CHUNK = 8192


class StreamError(RuntimeError):
    pass


def firmware_packing(packing):
    """The packing schedule the radio runs under a stream's packing: a reduced one is made from raw."""
    return 'raw' if packing in REDUCED else packing


def uses_sender(packing, piece=None):
    """Whether the stream leaves through mt7996-stream's own senders (reduced, or in pieces) rather
    than the driver's zero-copy export alone."""
    return packing in REDUCED or packing in SPLITS or bool(piece)


def uses_export(packing, piece=None):
    """Whether the driver's zero-copy export carries the stream, or some of it (split)."""
    return not uses_sender(packing, piece) or packing in SPLITS and not piece


def wire_rate(packing, sample_rate, piece=None):
    """Bits/s on the link of a stream at `sample_rate` under a packing: each chunk of 2048 samples,
    raw, packed or reduced, as one datagram, or as datagrams of at most `piece` bytes of it."""
    def on_wire(chunk):
        return chunk + (-(-chunk // piece) if piece else 1) * WIRE_OVERHEAD
    if packing in SPLITS:              # the radio's chunks and the senders', a datagram each at most
        share, (fmt, radio) = PACKED_SHARE[packing], SPLITS[packing]
        per_chunk = share * on_wire(radio) + (1 - share) * on_wire(REDUCED_CHUNK[fmt])
    elif packing in REDUCED:
        per_chunk = on_wire(REDUCED_CHUNK[packing])
    else:
        share = PACKED_SHARE[packing]
        per_chunk = share * on_wire(PACKED_CHUNK) + (1 - share) * on_wire(CHUNK)
    return sample_rate * 4 / CHUNK * per_chunk * 8


def split_rates(sample_rate, packing=SPLIT):
    """A split stream's bits/s on the link in its two parts (wire_rate is their sum): what the
    driver's export carries, the radio's own packed chunks, and what the unit's senders do, the
    chunks the unit reduces. `packing`: which of the split packings (SPLITS)."""
    share, (fmt, radio), chunks = PACKED_SHARE[packing], SPLITS[packing], sample_rate * 4 / CHUNK
    return (chunks * share * (radio + WIRE_OVERHEAD) * 8,
            chunks * (1 - share) * (REDUCED_CHUNK[fmt] + WIRE_OVERHEAD) * 8)


def datagram_rate(packing, sample_rate, piece):
    """Datagrams a second of a stream sent in pieces."""
    chunks = (REDUCED_CHUNK[packing],) if packing in REDUCED else \
        {'raw': (CHUNK,), 'full': (PACKED_CHUNK,), 'half': (CHUNK, PACKED_CHUNK)}[packing]
    return sample_rate * 4 / CHUNK * sum(-(-chunk // piece) for chunk in chunks) / len(chunks)


def mtu_needed(packing, piece=None):
    """The MTU the unit's port needs for a stream's datagrams."""
    if not uses_sender(packing, piece) or packing in SPLITS:
        return MIN_MTU                 # the driver's export checks for a whole raw slice
    chunk = REDUCED_CHUNK[packing] if packing in REDUCED else PACKED_CHUNK if packing == 'full' else CHUNK
    return (min(piece, chunk) if piece else chunk) + HEADERS


def largest_packet(packing, piece=None, unit_mtu=None):
    """The largest IP packet of a stream, which the receiving interface's MTU must admit. The
    senders put as many whole reduced slices into a datagram as the unit port's MTU holds
    (stream_argv's --datagram), each behind its own export header; beside the driver's export
    (a split packing) the larger of its datagrams and theirs."""
    need = mtu_needed(packing, piece)
    fmt = packing if packing in REDUCED else SPLITS.get(packing, (None,))[0]
    if fmt and not piece and unit_mtu:
        record = REDUCED_CHUNK[fmt] + HEADERS - IP_UDP
        senders = IP_UDP + max(1, (unit_mtu - IP_UDP) // record) * record
        need = senders if packing in REDUCED else max(need, senders)
    return need


def check_host_mtu(interface, mtu, address, packing, piece=None, unit_mtu=None):
    """check_mtu for the receiving end, where the controller runs on the host the stream goes to.
    An interface drops what is larger than its MTU without a word: the unit sends, and nothing
    arrives."""
    need = largest_packet(packing, piece, unit_mtu)
    if mtu < need:
        raise StreamError(f"this host's {interface} has an MTU of {mtu}, and packing {packing} sends packets of "
                          f'{need} bytes, which it would drop: sudo init/host/link up {interface} {address}/24 9216'
                          + ('' if piece else ' (or export.piece for small datagrams)'))


@dataclass(frozen=True)
class Result:
    status: int
    chunks: int
    seconds: float
    overrun: bool
    reader: dict | None           # mt7996-stream's summary line

    @property
    def text(self):
        return STATUS.get(self.status, f'status {self.status}')

    @property
    def ok(self):
        return self.status == 7


def wa_exited(page):
    """Whether the result page says the WA left the packer (wa_status bit 8)."""
    return bool(struct.unpack_from('<I', page, 16 + 4 * RES32.index('wa_status'))[0] >> 8 & 1)


def parse_result(page, reader=None):
    """The producer's result page (DONE_AT onwards)."""
    if len(page) < 16 + 4 * (len(RES32) + 2 * len(RES64)):
        return Result(-1, 0, 0.0, False, reader)
    magic, status = struct.unpack_from('<2I', page, 0)
    if magic != DONE_MAGIC:
        return Result(0, 0, 0.0, False, reader)
    raw = struct.unpack_from(f'<{len(RES32) + 2 * len(RES64)}I', page, 16)
    res = dict(zip(RES32, raw))
    res.update((k, raw[len(RES32) + 2 * i] | raw[len(RES32) + 2 * i + 1] << 32) for i, k in enumerate(RES64))
    return Result(status, res['chunks'], round(res['cycles'] / CORE_HZ, 3), status == 3, reader)


def _link(mbps):
    """--link for a path whose configuration says what its far end takes."""
    return ['--link', str(min(mbps, LINK_MBPS_MAX))] if mbps else []


def stream_argv(tool, export, dst_mac, packing='raw', mtu=None, second=None):
    """The pump, and what carries the slices to the host: the driver's zero-copy export, or the
    pump's own senders for a reduced packing or small datagrams. With the port's `mtu` known, a
    datagram of the senders carries as many whole slices as fit it. `second`: a second path
    (config.ExportPath, its dst_mac known), by which the driver's export and the senders send
    beside the first: the export shares the stream by the two links (--link where a path's
    link_mbps says its far end takes less), the senders take the paths in turn."""
    argv = [tool, DEVICE, '--seconds', str(STREAM_SECONDS), '--idle-ms', str(IDLE_MS),
            '--stop', f'{GO_ADDR:#010x}', f'{STOP_MAGIC:#010x}', '--threads', '0',
            '--go', f'{GO_ADDR:#010x}', f'{GO_MAGIC:#010x}']
    exported = ['--export', export.interface, export.src_ip, export.dst_ip, dst_mac, str(export.port)]
    if second:
        exported += _link(export.link_mbps) + ['--export', second.interface, second.src_ip, second.dst_ip,
                                               second.dst_mac, str(export.port)] + _link(second.link_mbps)
    exported += ['--ports', str(export.ports), '--drain-ms', str(DRAIN_MS)]
    if not uses_sender(packing, export.piece):
        return argv + exported + ['--export-cpu', str(EXPORT_CPU), '--cpu', str(PUMP_CPU)]
    if packing in SPLITS:              # both: the export thread shares the senders' CPUs, unbound
        argv += exported
    argv += ['--send', export.src_ip, export.dst_ip, str(export.port)]
    if second:
        argv += ['--send', second.src_ip, second.dst_ip, str(export.port)]
    argv += ['--ports', str(export.ports), '--senders', str(SENDERS)]
    if packing in SPLITS:
        argv += ['--format', SPLITS[packing][0], '--split']
    if packing in REDUCED:
        argv += ['--format', str(REDUCED[packing])]
    if export.piece:
        argv += ['--piece', str(export.piece)]
    elif mtu:
        argv += ['--datagram', str(mtu - IP_UDP)]
    return argv + ['--cpu', str(PUMP_CPU)]


class Stream:
    def __init__(self, unit):
        self.unit = unit

    def install_own(self, w, packing, paths=1):
        """Our own firmware: one STREAM command; our WM arms the route and ICAP0, starts the WA for
        packing, and runs the producer it carries, which waits for the pump's go word. The command
        is acknowledged when the stream has ended (collect_own). `paths` 2 is both of the band's
        capture paths (radio_cmd.h STREAM, experimental): a slice is then, beat by beat, two
        sample times of path 0 and the same two of path 1."""
        # one path is the command as it always was: the argument is given only for two
        req = w.radio_post('stream', wm_mod.RADIO_PACKING[firmware_packing(packing)], *([paths] if paths != 1 else []))
        # A stream is acknowledged when it has ended, seconds from now at the least. One
        # acknowledged at once was refused, and the pump is not started on it: it would wait for
        # a producer that is not there.
        w.sleep(REFUSAL_SECONDS)
        status = w.status()
        if status['radio_ack'] == req:
            res = status['radio_res']
            raise StreamError('our WM refused the stream: ' + wm_mod.STREAM_REFUSALS.get(res, f'result {res:#x}'))

    def collect_own(self, w, packing):
        """After the pump ended on our own WM: its STREAM command acknowledged (after the producer's
        hold, HOLD_CYCLES, 3 s after a WA run), then the result page through our WM."""
        text = self.unit.read(OUT_FILE, missing_ok=True).decode(errors='replace')
        reader = next((json.loads(line) for line in text.splitlines() if line.startswith('{"at":"stream"')), None)
        self.unit.run(f'rm -f {OUT_FILE} {DONE_FILE}')
        # The STREAM command is the one posted (another process may have posted it: the CLI).
        w.radio_wait(w.status()['radio_req'], 'stream', timeout=PRODUCER_RETURN_SECONDS)
        page = struct.pack(f'<{RESULT_WORDS}I', *w.session.ctl(read=(DONE_AT, RESULT_WORDS))[0])
        result = parse_result(page, reader)
        if firmware_packing(packing) != 'raw' and result.status > 0 and not wa_exited(page):
            raise StreamError('the WA did not leave the packer; reload the firmware')
        return result

    def check_interface(self, interface):
        """The unit's export port: it must exist and be up. Returns the link's negotiated speed in
        Mbit/s (None where the port does not report one) and its MTU."""
        name = shlex.quote(interface)
        path = f'/sys/class/net/{name}'
        text = self.unit.run(f'cat {path}/mtu {path}/operstate {path}/speed 2>/dev/null').stdout
        fields = text.decode(errors='replace').split()
        if len(fields) < 2 or not fields[0].isdigit():
            raise StreamError(f'the unit has no interface {interface}')
        if fields[1] == 'down':
            raise StreamError(f'{interface} is down')
        speed = int(fields[2]) if len(fields) > 2 and fields[2].isdigit() and int(fields[2]) > 0 else None
        return speed, int(fields[0])

    def port_frames(self, interfaces):
        """How many frames each of the unit's ports has sent since it started, by the port's own
        count (the hardware's, as the kernel reads it): {interface: frames}. A port whose count
        cannot be read is left out."""
        if not interfaces:
            return {}
        names = ' '.join(shlex.quote(name) for name in interfaces)
        text = self.unit.run(f'for p in {names}; do echo "$p $(cat /sys/class/net/$p/statistics/tx_packets '
                             '2>/dev/null)"; done').stdout.decode(errors='replace')
        frames = {}
        for line in text.splitlines():
            fields = line.split()
            if len(fields) == 2 and fields[0] in interfaces and fields[1].isdigit():
                frames[fields[0]] = int(fields[1])
        return frames

    def check_mtu(self, interface, mtu, packing, piece=None):
        """A datagram carries a whole slice (8 KiB raw: a jumbo MTU, 9216 provisioned) unless
        export.piece splits them."""
        need = mtu_needed(packing, piece)
        if mtu < need:
            raise StreamError(f'{interface} MTU is {mtu}; packing {packing} needs at least {need}'
                              + ('' if piece else ' (9216 provisioned), or export.piece for small datagrams'))

    def capabilities(self):
        """The driver's capabilities as the unit's mt7996-stream reads them (--info); None where
        it does not say: a tool from before the export by two ports, or a driver it does not
        open."""
        tool = shlex.quote(self.unit.tool('mt7996-stream'))
        text = self.unit.run(f'{tool} {DEVICE} --info 2>&1').stdout.decode(errors='replace')
        for line in text.splitlines():
            if line.startswith('{"at":"info"'):
                try:
                    caps = json.loads(line)['capabilities']
                except (ValueError, KeyError, TypeError):
                    return None
                return caps if isinstance(caps, int) and not isinstance(caps, bool) else None
        return None

    def far_mac(self, interface, ip):
        """The MAC that answers for `ip` at the far end of the unit's `interface`, or None: an ARP
        probe from the port, which needs no address there. A host answers it from whichever of
        its interfaces the cable ends at, with that interface's MAC, for any address it has: so
        this says which of a host's adapters a port reaches."""
        result = self.unit.run(f'arping -D -f -I {shlex.quote(interface)} -c 3 -w 2 {shlex.quote(ip)}', timeout=20)
        found = re.search(r'reply from \S+ \[([0-9A-Fa-f:]{17})\]', result.stdout.decode(errors='replace'))
        return found.group(1).lower() if found else None

    def route_by(self, interface, dst_ip):
        """What the unit sends to `dst_ip` through its network stack leaves by `interface`: a host
        route there. The unit's senders go by the routing table, which follows the unit's
        addresses and not its cables; the driver's export, addressed by port, needs none."""
        self.unit.check(f'ip route replace {shlex.quote(dst_ip)}/32 dev {shlex.quote(interface)}')

    def sender_address(self, interface, src_ip):
        """The unit's port has the address its senders send from, in a /24 (the unit's network
        script gives one to a second export port only where its settings name one; the driver's
        export needs none)."""
        name, address = shlex.quote(interface), shlex.quote(f'{src_ip}/24')
        self.unit.check(f'ip -4 -o addr show dev {name} | grep -q " {src_ip}/" || ip addr add {address} dev {name}')

    def launch(self, export, dst_mac, packing='raw', mtu=None, second=None):
        """Start mt7996-stream detached from this ssh session; it runs until stop()."""
        stream = shlex.join(stream_argv(self.unit.tool('mt7996-stream'), export, dst_mac, packing, mtu, second))
        job = f'{stream} > {OUT_FILE} 2>&1; echo done > {DONE_FILE}'
        self.unit.check(f'rm -f {OUT_FILE} {DONE_FILE}; setsid sh -c {shlex.quote(job)} < /dev/null > /dev/null 2>&1 &')

    def finished(self):
        return self.unit.run(f'test -e {DONE_FILE}').returncode == 0

    def signal_stop(self):
        self.unit.run('pids=$(pidof mt7996-stream) && kill -INT $pids; true')

    def wait_finished(self, timeout=30.0):
        """Until the job has written its done file, or neither the stream nor its result reader
        runs (a stream whose files were already collected, or one that never started)."""
        deadline = time.monotonic() + timeout
        while not self.finished():
            if not self._running():
                return
            if time.monotonic() > deadline:
                raise StreamError(f'the stream did not wind down in {timeout:.0f} s')
            time.sleep(0.2)

    def _running(self):
        return self.unit.run('pidof mt7996-stream > /dev/null').returncode == 0
