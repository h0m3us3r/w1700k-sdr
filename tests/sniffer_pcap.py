# SPDX-License-Identifier: MIT
"""Reads what the sniffer writes, for the tests, from the specifications and not from the
sniffer's source: pcapng (draft-ietf-opsawg-pcapng) or classic pcap; in front of every frame
the radiotap header (radiotap.org) or the per-packet information header (CACE's "PPI header
format" and "PPI-GEOLOCATION"); and where a frame was received, as PPI's GPS field or as the
pcapng option Kismet defines (kismetwireless.net/docs/dev/pcapng_gps). Standard library only
(helpers; no tests here)."""
import struct

LINKTYPE_IEEE802_11_RADIOTAP = 127
LINKTYPE_PPI = 192
DLT_IEEE802_11 = 105
PPI_COMMON, PPI_11N_MAC_PHY, PPI_GPS = 2, 4, 30002
PPI_FCS, PPI_BAD_FCS = 0x0001, 0x0004
PPI_GPS_FIX, PPI_GPS_DIFFERENTIAL = 0x0002, 0x0004
OPT_CUSTOM_BINARY = 2989            # pcapng: an option of somebody's own, which may be copied
KISMET_PEN = 55922                  # Kismet's IANA enterprise number

# radiotap's fields by bit: (name, size, alignment), as radiotap.org defines them
FIELDS = {0: ('tsft', 8, 8), 1: ('flags', 1, 1), 2: ('rate', 1, 1), 3: ('channel', 4, 2), 4: ('fhss', 2, 2),
          5: ('dbm_antsignal', 1, 1), 6: ('dbm_antnoise', 1, 1), 7: ('lock_quality', 2, 2),
          8: ('tx_attenuation', 2, 2), 9: ('db_tx_attenuation', 2, 2), 10: ('dbm_tx_power', 1, 1),
          11: ('antenna', 1, 1), 12: ('db_antsignal', 1, 1), 13: ('db_antnoise', 1, 1), 14: ('rx_flags', 2, 2),
          15: ('tx_flags', 2, 2), 16: ('rts_retries', 1, 1), 17: ('data_retries', 1, 1), 18: ('xchannel', 8, 4),
          19: ('mcs', 3, 1), 20: ('ampdu', 8, 4), 21: ('vht', 12, 2), 22: ('timestamp', 12, 8), 23: ('he', 12, 2),
          24: ('he_mu', 12, 2), 25: ('he_mu_other', 6, 2), 26: ('zero_length_psdu', 1, 1), 27: ('lsig', 4, 2)}
FLAG_SHORT_PREAMBLE, FLAG_FCS, FLAG_BAD_FCS = 0x02, 0x10, 0x40
CHANNEL_CCK, CHANNEL_OFDM, CHANNEL_2GHZ = 0x0020, 0x0040, 0x0080


def radiotap(packet):
    """(fields, header length) of the radiotap header `packet` begins with. Raises ValueError on
    anything the specification does not allow."""
    version, pad, length, present = struct.unpack_from('<BBHI', packet)
    if version or pad or length > len(packet):
        raise ValueError('not a radiotap header')
    if present & 0xE0000000:
        raise ValueError('more present words or namespaces than this reads')
    at, out = 8, {'present': present}
    for bit in range(29):
        if not present >> bit & 1:
            continue
        if bit not in FIELDS:
            raise ValueError(f'field {bit} is not defined')
        name, size, align = FIELDS[bit]
        while at % align:
            if packet[at]:
                raise ValueError(f'padding before {name} is not zero')
            at += 1
        raw = packet[at:at + size]
        at += size
        if name == 'tsft':
            out[name] = struct.unpack('<Q', raw)[0]
        elif name == 'channel':
            out['freq'], out['channel_flags'] = struct.unpack('<HH', raw)
        elif name in ('dbm_antsignal', 'dbm_antnoise'):
            out[name] = struct.unpack('<b', raw)[0]
        elif name == 'mcs':
            known, flags, index = raw
            out[name] = {'known': known, 'flags': flags, 'index': index, 'bw40': flags & 3 == 1,
                         'sgi': bool(flags & 0x04), 'greenfield': bool(flags & 0x08), 'ldpc': bool(flags & 0x10),
                         'stbc': flags >> 5 & 3}
        elif name == 'ampdu':
            ref, flags, crc, _ = struct.unpack('<IHBB', raw)
            out[name] = {'ref': ref, 'flags': flags, 'last_known': bool(flags & 0x04), 'last': bool(flags & 0x08),
                         'delimiter_crc_error': bool(flags & 0x10), 'delimiter_crc_known': bool(flags & 0x20),
                         'delimiter_crc': crc}
        elif name == 'timestamp':
            ts, accuracy, unit_position, flags = struct.unpack('<QHBB', raw)
            out[name] = {'ts': ts, 'accuracy': accuracy, 'unit': unit_position & 15, 'position': unit_position >> 4,
                         'flags': flags}
        else:
            out[name] = int.from_bytes(raw, 'little')
    if at != length:
        raise ValueError(f'the fields end at {at}, the header says {length}')
    return out, length


def _fixed3_7(raw):
    """Degrees: 0 to 3600000000 for -180 to +180."""
    if raw > 3600000000:
        raise ValueError('an angle outside its range')
    return (raw - 1800000000) / 1e7


def _fixed6_4(raw):
    """Metres: 0 to 3600000000 for -180000 to +180000."""
    if raw > 3600000000:
        raise ValueError('a height outside its range')
    return (raw - 1800000000) / 1e4


def _fixed3_6(raw):
    if raw > 999999999:
        raise ValueError('an error estimate outside its range')
    return raw / 1e6


def _geo(data, present, fields):
    """A fix's fields, which are 32 bits each and in the order of their bits. fields: {bit: (name,
    conversion)}; a bit that is set and not among them is an error."""
    out, at = {}, 0
    for bit in range(32):
        if not present >> bit & 1:
            continue
        if 1 << bit not in fields:
            raise ValueError(f'field {1 << bit:#x} of a fix is not one this reads')
        if at + 4 > len(data):
            raise ValueError('a fix ends before its fields do')
        name, convert = fields[1 << bit]
        out[name] = convert(struct.unpack_from('<I', data, at)[0])
        at += 4
    if at != len(data):
        raise ValueError('a fix is longer than its fields')
    if 'time_s' in out or 'time_frac_ns' in out:
        if out.get('time_frac_ns', 0) >= 10 ** 9:
            raise ValueError('a fraction of a second that is more than one')
        out['time_ns'] = out.pop('time_s', 0) * 10 ** 9 + out.pop('time_frac_ns', 0)
    return out


def kismet_gps(value):
    """Kismet's pcapng option, the value of a custom option: where the packet was received."""
    pen, magic, version, length, present = struct.unpack_from('<IBBHI', value)
    if pen != KISMET_PEN or magic != 0x47 or version != 1 or length != len(value) - 12:
        raise ValueError('not a GPS option of Kismet\'s')
    return _geo(value[12:], present, {0x2: ('lon', _fixed3_7), 0x4: ('lat', _fixed3_7), 0x8: ('alt', _fixed6_4),
                                      0x20: ('time_s', int), 0x40: ('time_frac_ns', int),
                                      0x80: ('eph', _fixed6_4), 0x100: ('epv', _fixed6_4)})


def ppi(packet):
    """(fields, header length) of the PPI header `packet` begins with: {'common': {...}, 'ht':
    {...} or absent, 'gps': {...} or absent}."""
    version, flags, length, dlt = struct.unpack_from('<BBHI', packet)
    if version or flags or length > len(packet) or dlt != DLT_IEEE802_11:
        raise ValueError('not a PPI header of unaligned fields before an 802.11 frame')
    at, out = 8, {}
    while at < length:
        kind, size = struct.unpack_from('<HH', packet, at)
        data = packet[at + 4:at + 4 + size]
        at += 4 + size
        if at > length:
            raise ValueError('a PPI field goes on past the header')
        if kind == PPI_COMMON and size == 20 and 'common' not in out:
            tsf, flags, rate, freq, channel_flags, hopset, pattern, signal, noise = struct.unpack('<QHHHHBBbb', data)
            if hopset or pattern or flags & ~(PPI_FCS | PPI_BAD_FCS):
                raise ValueError('802.11-Common: hopping, or flags this does not read')
            out['common'] = {'tsft': tsf, 'flags': flags, 'rate': rate, 'freq': freq, 'channel_flags': channel_flags,
                             'dbm_antsignal': None if signal == -128 else signal,
                             'dbm_antnoise': None if noise == -128 else noise}
        elif kind == PPI_11N_MAC_PHY and size == 48 and 'ht' not in out:
            flags, ampdu, delimiters, mcs, streams = struct.unpack_from('<IIBBB', data)
            rssi, ext_freq, ext_flags = data[11:20], *struct.unpack_from('<HH', data, 20)
            levels, evm = struct.unpack_from('<8b', data, 24), struct.unpack_from('<4I', data, 32)
            if (flags & ~0x4 or ampdu or delimiters or streams != 1 or rssi != b'\xff' * 9 or ext_freq or ext_flags
                    or levels[2:] != (-128,) * 6 or evm != (0,) * 4):
                raise ValueError('802.11n MAC+PHY: more than one stream of 20 MHz has')
            out['ht'] = {'index': mcs, 'sgi': bool(flags & 0x4),
                         'dbm_antsignal': None if levels[0] == -128 else levels[0],
                         'dbm_antnoise': None if levels[1] == -128 else levels[1]}
        elif kind == PPI_GPS and 'gps' not in out:
            version, pad, tag, present = struct.unpack_from('<BBHI', data)
            if version != 2 or pad or tag != size or size > 144:
                raise ValueError('a GPS tag of another version, or of two lengths')
            out['gps'] = _geo(data[8:], present, {0x1: ('flags', int), 0x2: ('lat', _fixed3_7), 0x4: ('lon', _fixed3_7),
                                                  0x8: ('alt', _fixed6_4), 0x20: ('time_s', int),
                                                  0x40: ('time_frac_ns', int), 0x80: ('eph', _fixed3_6),
                                                  0x100: ('epv', _fixed3_6)})
        else:
            raise ValueError(f'PPI field {kind} of {size} octets: unknown, or there twice')
    if at != length or 'common' not in out:
        raise ValueError('a PPI header without 802.11-Common, or of another length than it says')
    return out, length


def _header(linktype, packet):
    """A packet of either link type as {'radiotap' or 'ppi': fields, 'frame': ...}."""
    if linktype == LINKTYPE_PPI:
        fields, length = ppi(packet)
        return {'ppi': fields, 'frame': packet[length:], 'where': fields.get('gps'), 'option': None}
    fields, length = radiotap(packet)
    return {'radiotap': fields, 'frame': packet[length:], 'where': None, 'option': None}


def _options(body):
    """pcapng options as {code: [value, ...]}; the list must end with opt_endofopt."""
    out, at = {}, 0
    while at < len(body):
        code, length = struct.unpack_from('<HH', body, at)
        at += 4
        if code == 0:
            if length or at != len(body):
                raise ValueError('options do not end at their end')
            return out
        out.setdefault(code, []).append(body[at:at + length])
        at += -(-length // 4) * 4
    if out:
        raise ValueError('options without their end')
    return out


def read(data):
    """A capture as {'format', 'linktype', 'tsresol', 'if_name', 'snaplen', 'records': [{'t_ns',
    'packet', 'radiotap' or 'ppi', 'frame', 'dropped', 'where', 'option'}], 'stats': [{'t_ns',
    'received', 'dropped'}]}. where: the fix the record carries ({'lat', 'lon', and what else it
    has}), from the PPI header if that has it, else from the pcapng option, or None. option: the
    fix as the pcapng option has it, or None; a record may carry both."""
    out = {'records': [], 'stats': [], 'if_name': None, 'snaplen': None}
    if data[:4] in (b'\x4d\x3c\xb2\xa1', b'\xd4\xc3\xb2\xa1'):
        nanos = data[:4] == b'\x4d\x3c\xb2\xa1'
        major, minor, _, _, snaplen, linktype = struct.unpack_from('<HHiIII', data, 4)
        if (major, minor) != (2, 4):
            raise ValueError('pcap version')
        out.update(format='pcap', linktype=linktype, snaplen=snaplen, tsresol=9 if nanos else 6)
        at = 24
        while at < len(data):
            sec, frac, caplen, origlen = struct.unpack_from('<IIII', data, at)
            if caplen != origlen or at + 16 + caplen > len(data) or frac >= (10 ** 9 if nanos else 10 ** 6):
                raise ValueError('a pcap record is cut short or cut down')
            packet = data[at + 16:at + 16 + caplen]
            out['records'].append({'t_ns': sec * 10 ** 9 + frac * (1 if nanos else 1000), 'packet': packet,
                                   'dropped': 0, **_header(linktype, packet)})
            at += 16 + caplen
        return out
    out['format'] = 'pcapng'
    at, interfaces, sections = 0, 0, 0
    while at < len(data):
        kind, total = struct.unpack_from('<II', data, at)
        if total % 4 or total < 12 or at + total > len(data) or struct.unpack_from('<I', data, at + total - 4)[0] != total:
            raise ValueError(f'block at {at}: its lengths do not agree')
        body = data[at + 8:at + total - 4]
        at += total
        if kind == 0x0A0D0D0A:
            magic, major, minor, section = struct.unpack_from('<IHHq', body)
            if magic != 0x1A2B3C4D or major != 1 or minor != 0 or section != -1:
                raise ValueError('section header')
            _options(body[16:])
            sections += 1
        elif kind == 1:
            linktype, reserved, snaplen = struct.unpack_from('<HHI', body)
            options = _options(body[8:])
            out.update(linktype=linktype, snaplen=snaplen, tsresol=options.get(9, [b'\x06'])[0][0],
                       if_name=options[2][0].decode() if 2 in options else None)
            interfaces += 1
        elif kind == 6:
            interface, high, low, caplen, origlen = struct.unpack_from('<IIIII', body)
            if interface >= interfaces or caplen != origlen:
                raise ValueError('a packet of no interface, or cut down')
            packet = body[20:20 + caplen]
            options = _options(body[20 + -(-caplen // 4) * 4:])
            if set(options) - {4, OPT_CUSTOM_BINARY} or any(len(values) != 1 for values in options.values()):
                raise ValueError('a packet with options this does not read, or with one twice')
            record = {'t_ns': high << 32 | low, 'packet': packet, **_header(out['linktype'], packet),
                      'dropped': struct.unpack('<Q', options[4][0])[0] if 4 in options else 0}
            if OPT_CUSTOM_BINARY in options:
                record['option'] = kismet_gps(options[OPT_CUSTOM_BINARY][0])
                if record['where'] is None:
                    record['where'] = record['option']
            out['records'].append(record)
        elif kind == 5:
            interface, high, low = struct.unpack_from('<III', body)
            options = _options(body[12:])
            out['stats'].append({'t_ns': high << 32 | low, 'received': struct.unpack('<Q', options[4][0])[0],
                                 'dropped': struct.unpack('<Q', options[5][0])[0]})
        else:
            raise ValueError(f'a block of type {kind:#x}')
    if sections != 1 or interfaces != 1:
        raise ValueError('one section and one interface are expected')
    return out
