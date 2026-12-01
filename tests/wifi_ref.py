# SPDX-License-Identifier: MIT
"""A reference 802.11 transmitter for the sniffer's tests (helpers only).

Written from IEEE Std 802.11 clause by clause, in NumPy, apart from the receiver it tests
(sniffer/src): DSSS and CCK (clauses 15 and 16: 1, 2, 5.5 and 11 Mbit/s, long and short
preamble), OFDM (clause 17: 6 to 54 Mbit/s) and HT mixed format with one spatial stream in
20 MHz (clause 19: MCS 0 to 7, either guard interval, A-MPDU). Each modulator returns the PPDU
at its own sample rate: OFDM at 20 Msps, DSSS as chips at 11 Mchip/s.

`Scene` places PPDUs on Wi-Fi channels of one wideband capture (the radio's band 0 at an LO and
a sample rate), each with its own level, carrier offset and start, adds noise and writes the
capture as the driver's stream ring holds it: slices of 2048 sample words
(include/hw/mt7996/iq_format.h).

What the standard itself prints is held in tests/test_sniffer_ref.py, so the reference is not
only checked against the receiver and the receiver against it.
"""
import struct
import zlib

import numpy as np

FS_OFDM = 20e6
CHIP_RATE = 11e6

# --- bits -------------------------------------------------------------------------------------


def bits_of(data):
    """Octets as bits, each octet least significant bit first (the order of transmission)."""
    return np.unpackbits(np.frombuffer(bytes(data), dtype=np.uint8), bitorder='little')


def octets_of(bits):
    return np.packbits(np.asarray(bits, dtype=np.uint8), bitorder='little').tobytes()


def int_bits(value, count):
    """`count` bits of an integer, least significant first."""
    return np.array([(value >> i) & 1 for i in range(count)], dtype=np.uint8)


def fcs(mpdu_body):
    """A frame with its FCS appended (CRC-32 as IEEE 802.3, least significant octet first)."""
    return bytes(mpdu_body) + struct.pack('<I', zlib.crc32(bytes(mpdu_body)) & 0xFFFFFFFF)


# --- the convolutional code, scrambler and interleavers (17.3.5.5 to 17.3.5.7) -----------------

def scramble_sequence(seed, count):
    """The scrambler's output S(x) = x^7 + x^4 + 1 from a 7-bit state (x1 = bit 0 .. x7 = bit 6
    of `seed`... as a list x[0..6] = x1..x7)."""
    x = [(seed >> i) & 1 for i in range(7)]
    out = np.empty(count, dtype=np.uint8)
    for n in range(count):
        fb = x[3] ^ x[6]
        out[n] = fb
        x = [fb] + x[:6]
    return out


def conv_encode(bits):
    """Rate 1/2, K = 7, g0 = 133, g1 = 171 (octal): A then B for every input bit."""
    u = np.concatenate([np.zeros(6, dtype=np.uint8), np.asarray(bits, dtype=np.uint8)])
    n = len(bits)
    a = u[6:6 + n] ^ u[4:4 + n] ^ u[3:3 + n] ^ u[1:1 + n] ^ u[0:n]
    b = u[6:6 + n] ^ u[5:5 + n] ^ u[4:4 + n] ^ u[3:3 + n] ^ u[0:n]
    return np.stack([a, b], axis=1).reshape(-1)


def viterbi_ml(soft, end_state=None):
    """A most likely message of the code for `soft` (two values a bit, positive: a one; zero:
    unknown) and how likely, as (bits, metric): add, compare and select over all 64 states in
    floating point, the trellis taken from conv_encode itself. Nothing is fast about it; the
    receiver's decoder is held to finding a message of the same metric."""
    soft = np.asarray(soft, dtype=float).reshape(-1, 2)
    out = np.zeros((64, 2, 2))
    for state in range(64):                 # the last six inputs, the newest in bit 0
        history = [(state >> k) & 1 for k in range(5, -1, -1)]
        for u in (0, 1):
            out[state, u] = 2.0 * conv_encode(np.array(history + [u], dtype=np.uint8))[-2:] - 1
    into = np.arange(64)
    older, newer, u = into >> 1, (into >> 1) | 32, into & 1
    o_older, o_newer = out[older, u], out[newer, u]
    metric = np.full(64, -np.inf)
    metric[0] = 0.0
    came = np.zeros((len(soft), 64), dtype=bool)
    for t, x in enumerate(soft):
        a, b = metric[older] + o_older @ x, metric[newer] + o_newer @ x
        came[t] = b > a
        metric = np.where(came[t], b, a)
    state = int(np.argmax(metric)) if end_state is None else end_state
    best = float(metric[state])
    bits = np.zeros(len(soft), dtype=np.uint8)
    for t in range(len(soft) - 1, -1, -1):
        bits[t] = state & 1
        state = (state >> 1) | (32 if came[t, state] else 0)
    return bits, best


def code_metric(bits, soft):
    """How likely `bits` are as the message behind `soft`, on viterbi_ml's scale."""
    return float(np.dot(2.0 * conv_encode(np.asarray(bits, dtype=np.uint8)) - 1, np.asarray(soft, dtype=float)))


PUNCTURE = {(1, 2): [1, 1], (2, 3): [1, 1, 1, 0], (3, 4): [1, 1, 1, 0, 0, 1],
            (5, 6): [1, 1, 1, 0, 0, 1, 1, 0, 0, 1]}


def puncture(coded, rate):
    keep = np.resize(np.array(PUNCTURE[rate], dtype=bool), len(coded))
    return coded[keep]


def interleave_map(n_cbps, n_bpsc, n_col=16):
    """j[k]: where coded bit k of a symbol goes. n_col 16 is clause 17, 13 the HT 20 MHz one."""
    s = max(n_bpsc // 2, 1)
    k = np.arange(n_cbps)
    n_row = n_cbps // n_col
    i = n_row * (k % n_col) + k // n_col
    return s * (i // s) + (i + n_cbps - (n_col * i) // n_cbps) % s


def interleave(bits, n_bpsc, n_col=16):
    out = np.empty_like(bits)
    out[interleave_map(len(bits), n_bpsc, n_col)] = bits
    return out


# --- constellations (17.3.5.8) ------------------------------------------------------------------

GRAY = {1: [-1, 1], 2: [-3, -1, 3, 1], 3: [-7, -5, -1, -3, 7, 5, 1, 3]}       # index: b0 b1 b2 as a number, b0 first
KMOD = {1: 1.0, 2: 1 / np.sqrt(2), 4: 1 / np.sqrt(10), 6: 1 / np.sqrt(42)}


def qam_map(bits, n_bpsc):
    bits = np.asarray(bits).reshape(-1, n_bpsc)
    if n_bpsc == 1:
        return (2.0 * bits[:, 0] - 1).astype(np.complex128)
    half = n_bpsc // 2
    table = np.array(GRAY[half], dtype=float)
    weights = 1 << np.arange(half - 1, -1, -1)
    i = table[bits[:, :half] @ weights]
    q = table[bits[:, half:] @ weights]
    return (i + 1j * q) * KMOD[n_bpsc]


# --- OFDM (clause 17) ---------------------------------------------------------------------------

# rate Mbit/s: (bits per subcarrier, code rate, RATE field R1..R4)
OFDM_RATES = {6: (1, (1, 2), '1101'), 9: (1, (3, 4), '1111'), 12: (2, (1, 2), '0101'),
              18: (2, (3, 4), '0111'), 24: (4, (1, 2), '1001'), 36: (4, (3, 4), '1011'),
              48: (6, (2, 3), '0001'), 54: (6, (3, 4), '0011')}
LTF_SEQ = np.array([1, 1, -1, -1, 1, 1, -1, 1, -1, 1, 1, 1, 1, 1, 1, -1, -1, 1, 1, -1, 1, -1, 1, 1, 1, 1,
                    0, 1, -1, -1, 1, 1, -1, 1, -1, 1, -1, -1, -1, -1, -1, 1, 1, -1, -1, 1, -1, 1, -1, 1, 1, 1, 1],
                   dtype=float)                           # k = -26 .. 26
HT_LTF_SEQ = np.concatenate([[1, 1], LTF_SEQ, [-1, -1]])   # k = -28 .. 28
STF_TONES = {-24: 1, -20: -1, -16: 1, -12: -1, -8: -1, -4: 1, 4: -1, 8: -1, 12: 1, 16: 1, 20: 1, 24: 1}
PILOT_K = (-21, -7, 7, 21)
PILOT_BASE = np.array([1, 1, 1, -1], dtype=float)
POLARITY = 1.0 - 2.0 * scramble_sequence(0x7F, 127)         # p_0 .. p_126
DATA_K = [k for k in range(-26, 27) if k != 0 and k not in PILOT_K]
HT_DATA_K = [k for k in range(-28, 29) if k != 0 and k not in PILOT_K]


def ofdm_symbol(tones, cp=16, used=52):
    """One symbol from {subcarrier: value}: the 64-point inverse transform behind its cyclic
    prefix, at unit mean power over `used` subcarriers of unit magnitude."""
    grid = np.zeros(64, dtype=np.complex128)
    for k, value in tones.items():
        grid[k % 64] = value
    time = np.fft.ifft(grid) * 64 / np.sqrt(used)
    return np.concatenate([time[64 - cp:], time]) if cp else time


def stf(length=160):
    tones = {k: np.sqrt(13 / 6) * sign * (1 + 1j) for k, sign in STF_TONES.items()}
    return np.resize(ofdm_symbol(tones, cp=0), length)


def ltf():
    period = ofdm_symbol({k: LTF_SEQ[k + 26] for k in range(-26, 27) if k})[16:]
    return np.concatenate([period[32:], period, period])


def pilots(n, base=PILOT_BASE):
    return {k: base[i] * POLARITY[n % 127] for i, k in enumerate(PILOT_K)}


def signal_field(rate, length):
    n_bpsc, code, rbits = OFDM_RATES[rate]
    bits = np.concatenate([[int(c) for c in rbits], [0], int_bits(length, 12)]).astype(np.uint8)
    # int(): NumPy 1's uint64 and a Python int have no integer type in common
    bits = np.concatenate([bits, [int(bits.sum()) & 1], np.zeros(6, dtype=np.uint8)]).astype(np.uint8)
    return bits


def bpsk_symbol(bits24_coded, n, rotate=1.0):
    values = qam_map(interleave(bits24_coded, 1), 1) * rotate
    tones = dict(zip(DATA_K, values))
    tones.update(pilots(n))
    return ofdm_symbol(tones)


def data_bits(psdu, n_dbps, seed):
    """SERVICE, the PSDU, tail and pad, scrambled, the tail put back to zeros (17.3.5.3, .4)."""
    n_sym = -(-(16 + 8 * len(psdu) + 6) // n_dbps)
    raw = np.zeros(n_sym * n_dbps, dtype=np.uint8)
    raw[16:16 + 8 * len(psdu)] = bits_of(psdu)
    out = raw ^ scramble_sequence(seed, len(raw))
    out[16 + 8 * len(psdu):16 + 8 * len(psdu) + 6] = 0
    return out, n_sym


def ofdm_ppdu(psdu, rate, seed=0x5D):
    """A clause 17 PPDU at 20 Msps: preamble, SIGNAL, DATA. `seed`: the scrambler's first state."""
    n_bpsc, code, _ = OFDM_RATES[rate]
    n_cbps = 48 * n_bpsc
    n_dbps = n_cbps * code[0] // code[1]
    bits, n_sym = data_bits(psdu, n_dbps, seed)
    coded = puncture(conv_encode(bits), code).reshape(n_sym, n_cbps)
    out = [stf(), ltf(), bpsk_symbol(conv_encode(signal_field(rate, len(psdu))), 0)]
    for n in range(n_sym):
        tones = dict(zip(DATA_K, qam_map(interleave(coded[n], n_bpsc), n_bpsc)))
        tones.update(pilots(n + 1))
        out.append(ofdm_symbol(tones))
    return np.concatenate(out)


# --- HT mixed format, one spatial stream, 20 MHz (clause 19) ------------------------------------

HT_MCS = {0: (1, (1, 2)), 1: (2, (1, 2)), 2: (2, (3, 4)), 3: (4, (1, 2)), 4: (4, (3, 4)),
          5: (6, (2, 3)), 6: (6, (3, 4)), 7: (6, (5, 6))}


def crc8(bits):
    """The HT-SIG and A-MPDU delimiter CRC: x^8 + x^2 + x + 1 from all ones, complemented;
    c7 first (19.3.9.4.4)."""
    c = [1] * 8
    for b in bits:
        fb = c[7] ^ int(b)
        c = [fb, c[0] ^ fb, c[1] ^ fb, c[2], c[3], c[4], c[5], c[6]]
    return np.array([1 - c[i] for i in range(7, -1, -1)], dtype=np.uint8)


def ht_sig(mcs, length, sgi=False, aggregation=False, cbw40=False, stbc=0, ldpc=False, ness=0,
           smoothing=True, not_sounding=True):
    first = np.concatenate([int_bits(mcs, 7), [int(cbw40)], int_bits(length, 16)])
    second = np.concatenate([[int(smoothing), int(not_sounding), 1, int(aggregation)], int_bits(stbc, 2),
                             [int(ldpc), int(sgi)], int_bits(ness, 2)])
    body = np.concatenate([first, second]).astype(np.uint8)
    return np.concatenate([body, crc8(body), np.zeros(6, dtype=np.uint8)]).astype(np.uint8)


def ht_txtime_us(n_sym, sgi):
    """After the legacy preamble and L-SIG (20 us): HT-SIG 8, HT-STF 4, one HT-LTF 4, the data."""
    data = n_sym * 3.6 if sgi else n_sym * 4.0
    return 20 + 8 + 4 + 4 + (4 * -(-data // 4) if sgi else data)


def ht_ppdu(psdu, mcs, sgi=False, aggregation=False, seed=0x5D, **sig):
    """An HT-mixed PPDU at 20 Msps: the legacy preamble and L-SIG (6 Mbit/s and a length that
    covers the frame), HT-SIG, HT-STF, one HT-LTF, the data symbols."""
    n_bpsc, code = HT_MCS[mcs]
    n_cbps = 52 * n_bpsc
    n_dbps = n_cbps * code[0] // code[1]
    bits, n_sym = data_bits(psdu, n_dbps, seed)
    coded = puncture(conv_encode(bits), code).reshape(n_sym, n_cbps)
    l_length = int(-(-(ht_txtime_us(n_sym, sgi) - 20) // 4) * 3 - 3)
    sig_coded = conv_encode(ht_sig(mcs, len(psdu), sgi, aggregation, **sig))
    out = [stf(), ltf(), bpsk_symbol(conv_encode(signal_field(6, l_length)), 0),
           bpsk_symbol(sig_coded[:48], 1, rotate=1j), bpsk_symbol(sig_coded[48:], 2, rotate=1j),
           stf(80),
           ofdm_symbol({k: HT_LTF_SEQ[k + 28] for k in range(-28, 29) if k}, used=56)]
    cp = 8 if sgi else 16
    for n in range(n_sym):
        tones = dict(zip(HT_DATA_K, qam_map(interleave(coded[n], n_bpsc, 13), n_bpsc)))
        tones.update(pilots(n + 3, np.roll(PILOT_BASE, -n)))
        out.append(ofdm_symbol(tones, cp=cp, used=56))
    return np.concatenate(out)


def ampdu(mpdus):
    """MPDUs (each with its FCS) as one A-MPDU: a delimiter before each, padded to four octets."""
    out = b''
    for i, mpdu in enumerate(mpdus):
        head = np.concatenate([np.zeros(4, dtype=np.uint8), int_bits(len(mpdu), 12)])
        out += octets_of(np.concatenate([head, crc8(head)])) + b'N' + bytes(mpdu)
        if i + 1 < len(mpdus):
            out += b'\0' * (-len(mpdu) % 4)
    return out


# --- DSSS and CCK (clauses 15 and 16) -----------------------------------------------------------

BARKER = np.array([1, -1, 1, 1, -1, 1, 1, 1, -1, -1, -1], dtype=float)
DSSS_SIGNAL = {1: 0x0A, 2: 0x14, 5.5: 0x37, 11: 0x6E}
DQPSK = {(0, 0): 0, (0, 1): 1, (1, 1): 2, (1, 0): 3}          # quarter turns, (d0, d1), d0 first
QPSK = {(0, 0): 0, (0, 1): 1, (1, 0): 2, (1, 1): 3}


def dsss_scramble(bits, state):
    """The self-synchronising scrambler G(z) = z^-7 + z^-4 + 1; `state`: its seven last outputs,
    the latest first."""
    hist = list(state)
    out = np.empty(len(bits), dtype=np.uint8)
    for n, b in enumerate(bits):
        s = int(b) ^ hist[3] ^ hist[6]
        out[n] = s
        hist = [s] + hist[:6]
    return out


def crc16_plcp(bits):
    """CCITT CRC-16 of the PLCP header, from all ones, complemented, high-order bit first."""
    r = 0xFFFF
    for b in bits:
        fb = ((r >> 15) & 1) ^ int(b)
        r = (r << 1) & 0xFFFF
        if fb:
            r ^= 0x1021
    r ^= 0xFFFF
    return np.array([(r >> i) & 1 for i in range(15, -1, -1)], dtype=np.uint8)


def plcp_header(rate, octets):
    micros = {1: 8 * octets, 2: 4 * octets}.get(rate)
    service = 0x04                                         # locked clocks
    if micros is None:
        micros = -(-octets * 8 * 2 // int(rate * 2))
        if rate == 11 and micros * 11 // 8 > octets:        # the length extension (16.2.3.5)
            service |= 0x80
    body = np.concatenate([int_bits(DSSS_SIGNAL[rate], 8), int_bits(service, 8), int_bits(micros, 16)])
    return np.concatenate([body, crc16_plcp(body)]).astype(np.uint8)


def cck_chips(phi):
    """One CCK code word from its four phases, in quarter turns (16.4.6.5)."""
    p1, p2, p3, p4 = phi
    turns = np.array([p1 + p2 + p3 + p4, p1 + p3 + p4, p1 + p2 + p4, p1 + p4 + 2,
                      p1 + p2 + p3, p1 + p3, p1 + p2 + 2, p1])
    return 1j ** (turns % 4)


def dsss_ppdu(psdu, rate, short=False):
    """A DSSS or CCK PPDU as complex chips at 11 Mchip/s."""
    if short and rate == 1:
        raise ValueError('the short preamble carries 2, 5.5 and 11 Mbit/s')
    if short:
        sync = np.zeros(56, dtype=np.uint8)
        sfd = int_bits(0x05CF, 16)
        state = [0, 0, 1, 1, 0, 1, 1][::-1]                # [001 1011], leftmost in the first delay
    else:
        sync = np.ones(128, dtype=np.uint8)
        sfd = int_bits(0xF3A0, 16)
        state = [1, 1, 0, 1, 1, 0, 0][::-1]                # [110 1100]
    head = plcp_header(rate, len(psdu))
    stream = dsss_scramble(np.concatenate([sync, sfd, head, bits_of(psdu)]), state[::-1])
    n_pre = len(sync) + 16
    phase = 0                                              # quarter turns
    chips = []
    for b in stream[:n_pre]:                               # DBPSK, 1 Mbit/s
        phase = (phase + 2 * int(b)) % 4
        chips.append(BARKER * 1j ** phase)
    hbits = stream[n_pre:n_pre + 48]
    body = stream[n_pre + 48:]
    if short:                                              # the header at 2 Mbit/s
        for d0, d1 in hbits.reshape(-1, 2):
            phase = (phase + DQPSK[(int(d0), int(d1))]) % 4
            chips.append(BARKER * 1j ** phase)
    else:
        for b in hbits:
            phase = (phase + 2 * int(b)) % 4
            chips.append(BARKER * 1j ** phase)
    if rate == 1:
        for b in body:
            phase = (phase + 2 * int(b)) % 4
            chips.append(BARKER * 1j ** phase)
    elif rate == 2:
        for d0, d1 in body.reshape(-1, 2):
            phase = (phase + DQPSK[(int(d0), int(d1))]) % 4
            chips.append(BARKER * 1j ** phase)
    else:
        per = 4 if rate == 5.5 else 8
        for n, d in enumerate(body.reshape(-1, per)):
            phase = (phase + DQPSK[(int(d[0]), int(d[1]))] + (2 if n % 2 else 0)) % 4
            if rate == 5.5:
                phi = (phase, 2 * int(d[2]) + 1, 0, 2 * int(d[3]))
            else:
                phi = (phase, QPSK[(int(d[2]), int(d[3]))], QPSK[(int(d[4]), int(d[5]))],
                       QPSK[(int(d[6]), int(d[7]))])
            chips.append(cck_chips(phi))
    return np.concatenate(chips)


# --- sample rates, channels and the wideband scene ----------------------------------------------

def resample(x, fs_in, fs_out, cutoff=None, start=0.0, half_width=24):
    """`x` at fs_in as samples at fs_out, from `start` seconds into it, through a Kaiser-windowed
    sinc of `cutoff` Hz (default: 0.45 of the lower rate)."""
    x = np.asarray(x, dtype=np.complex128)
    cutoff = cutoff or 0.45 * min(fs_in, fs_out)
    span = half_width * max(1.0, fs_in / (2 * cutoff) / 1.0) / fs_in      # seconds each side
    taps = int(np.ceil(span * fs_in))
    n_out = int(np.floor((len(x) / fs_in - start) * fs_out))
    t = start + np.arange(n_out) / fs_out
    centre = np.floor(t * fs_in).astype(np.int64)
    out = np.zeros(n_out, dtype=np.complex128)
    padded = np.concatenate([np.zeros(taps, dtype=np.complex128), x, np.zeros(taps + 1, dtype=np.complex128)])
    for m in range(-taps + 1, taps + 1):
        tau = t - (centre + m) / fs_in
        window = np.i0(8.0 * np.sqrt(np.clip(1 - (tau / span) ** 2, 0, None))) / np.i0(8.0)
        out += padded[centre + m + taps] * (2 * cutoff / fs_in) * np.sinc(2 * cutoff * tau) * window
    return out


def chips_to_samples(chips, fs):
    """DSSS chips as a waveform at fs: rectangular chips, band-limited to 9 MHz each side."""
    return resample(np.repeat(chips, 4), 4 * CHIP_RATE, fs, cutoff=min(9e6, 0.45 * fs))


def channel_hz(channel):
    return 2484e6 if channel == 14 else 2407e6 + 5e6 * channel


class Scene:
    """One wideband capture of the 2.4 GHz band, as the radio's stream holds it."""

    def __init__(self, seconds, fs=160e6, lo_hz=2442e6, noise_rms=20.0, seed=1):
        self.fs, self.lo_hz, self.noise_rms = fs, lo_hz, noise_rms
        self.rng = np.random.default_rng(seed)
        self.n = int(seconds * fs) // 2048 * 2048
        self.x = np.zeros(self.n, dtype=np.complex128)
        self.placed = []
        self.noise = None

    def add(self, wave, fs_wave, channel, at, snr_db=30.0, cfo_hz=0.0, clock_ppm=None, phase=0.0,
            taps=None):
        """A PPDU on `channel` from `at` seconds: its level `snr_db` above the noise in 20 MHz,
        its carrier `cfo_hz` off and its clock off by the same share (or `clock_ppm`), through
        the multipath `taps` (at 20 Msps)."""
        fc = channel_hz(channel)
        ppm = cfo_hz / fc * 1e6 if clock_ppm is None else clock_ppm
        wave = np.asarray(wave, dtype=np.complex128)
        if taps is not None:
            wave = np.convolve(resample(wave, fs_wave, 20e6) if fs_wave != 20e6 else wave, taps)
            fs_wave = 20e6
        wide = resample(wave, fs_wave * (1 + ppm * 1e-6), self.fs, cutoff=min(0.475 * fs_wave, 10e6))
        # the noise in 20 MHz of a capture whose noise is noise_rms over fs
        noise20 = self.noise_rms * np.sqrt(20e6 / self.fs)
        level = noise20 * 10 ** (snr_db / 20) / np.sqrt(np.mean(np.abs(wide) ** 2))
        first = int(round(at * self.fs))
        n = np.arange(len(wide))
        shift = np.exp(2j * np.pi * (fc - self.lo_hz + cfo_hz) * (first + n) / self.fs + 1j * phase)
        end = min(self.n, first + len(wide))
        self.x[first:end] += (wide * level * shift)[:end - first]
        self.placed.append({'channel': channel, 'first': first, 'samples': len(wide), 'snr_db': snr_db})
        return first

    def samples(self, dc=0j, image_db=None, image_phase=0.7, through=None):
        """The capture: what was added, the receiver's noise (the same however often this is
        asked), a DC offset, and with `image_db` the mirror image an uncorrected receiver adds:
        the conjugate of everything, that many dB down. `through`: what the receiver does to
        what its front end takes in (the frames and that noise) before the rest."""
        if self.noise is None:
            self.noise = (self.rng.standard_normal(self.n) + 1j * self.rng.standard_normal(self.n)) * self.noise_rms / np.sqrt(2)
        x = self.x + self.noise
        if through is not None:
            x = through(x)
        if image_db is not None:
            x = x + 10 ** (-image_db / 20) * np.exp(1j * image_phase) * np.conj(x)
        return x + dc

    def words(self, dc=0j, **how):
        """The capture as sample words: I in [29:16], Q in [13:0], 14-bit two's complement."""
        x = self.samples(dc, **how)
        i = np.clip(np.round(x.real), -8192, 8191).astype(np.int32) & 0x3FFF
        q = np.clip(np.round(x.imag), -8192, 8191).astype(np.int32) & 0x3FFF
        return ((i << 16) | q).astype('<u4')

    def write(self, path, dc=0j, **how):
        """The capture as a replay file: raw slices back to back."""
        with open(path, 'wb') as f:
            f.write(self.words(dc, **how).tobytes())


# --- frames --------------------------------------------------------------------------------------

def mac(text):
    return bytes(int(part, 16) for part in text.split(':'))


def beacon(ssid, bssid='02:00:00:00:00:01', channel=6, seq=0):
    body = struct.pack('<QHH', 0x0123456789, 100, 0x0401)
    body += bytes([0, len(ssid)]) + ssid.encode() + bytes([1, 4, 0x82, 0x84, 0x8B, 0x96, 3, 1, channel])
    head = struct.pack('<HH', 0x0080, 0) + b'\xff' * 6 + mac(bssid) + mac(bssid) + struct.pack('<H', seq << 4)
    return fcs(head + body)


def data_frame(payload, da='02:00:00:00:00:02', sa='02:00:00:00:00:03', bssid='02:00:00:00:00:01', seq=0):
    head = struct.pack('<HH', 0x0208, 44) + mac(da) + mac(bssid) + mac(sa) + struct.pack('<H', seq << 4)
    return fcs(head + b'\xaa\xaa\x03\x00\x00\x00\x08\x00' + bytes(payload))


def qos_data_frame(payload, seq=0, **addr):
    frame = data_frame(payload, seq=seq, **addr)[:-4]
    frame = struct.pack('<H', 0x0288) + frame[2:24] + struct.pack('<H', 0) + frame[24:]
    return fcs(frame)


def ack(ra='02:00:00:00:00:03'):
    return fcs(struct.pack('<HH', 0x00D4, 0) + mac(ra))
