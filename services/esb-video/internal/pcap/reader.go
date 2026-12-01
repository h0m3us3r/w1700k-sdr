package pcap

import (
	"bufio"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"time"
)

const hexDigits = "0123456789abcdef"

var (
	byteTable            [256]uint8
	videoBurstSummaries  [256]string
	videoEOISummaries    [256]string
	audioBurstSummaries  [256]string
	videoRstSummaries    [8][256]string
)

func init() {
	for i := 0; i < 256; i++ {
		byteTable[i] = uint8(i)
		videoBurstSummaries[i] = fmt.Sprintf("ShockBurst 32B JPEG Data | Seq 0x%02x", i)
		videoEOISummaries[i] = fmt.Sprintf("JPEG End of Image (FFD9) | Seq 0x%02x", i)
		audioBurstSummaries[i] = fmt.Sprintf("ShockBurst Audio Start (A5A5A5A5) | Seq 0x%02x", i)
		for r := 0; r < 8; r++ {
			videoRstSummaries[r][i] = fmt.Sprintf("JPEG Slice Marker (RST%d) | Seq 0x%02x", r, i)
		}
	}
}

const (
	MagicMicroLE = 0xa1b2c3d4
	MagicMicroBE = 0xd4c3b2a1
	MagicNanoLE  = 0xa1b23c4d
	MagicNanoBE  = 0x4d3cb2a1

	LinkTypeUser0 = 147

	ESBHeaderSize  = 18
	MaxPacketBytes = 65536
	ESBAddrMax     = 5

	FlagCRC16    = 0x01 // 1 = CRC-16 (2 bytes), 0 = CRC-8 (1 byte); all emitted PCAP frames passed CRC
	FlagCRCOK    = 0x01 // legacy alias kept for callers if any
	FlagESB      = 0x02 // 1 = Enhanced ShockBurst (9-bit PCF), 0 = ShockBurst (no PCF)
	FlagXN297    = 0x04 // 1 = XN297 whitened framing
	FlagNoAck    = 0x08 // 1 = NO_ACK bit set
	FlagHaveDBM  = 0x10 // 1 = RSSI/Noise are calibrated/estimated dBm, 0 = dBFS
	FlagVideo257 = 0x20 // 1 = 257-bit video frame (9-bit header + 31B aligned payload emitted as 32B)

	Rate250Kbps = 0
	Rate1Mbps   = 1
	Rate2Mbps   = 2
)

// GlobalHeader holds the 24-byte libpcap stream header.
type GlobalHeader struct {
	Magic        uint32
	VersionMajor uint16
	VersionMinor uint16
	ThisZone     int32
	SigFigs      uint32
	SnapLen      uint32
	LinkType     uint32
	NanoSec      bool
	ByteOrder    binary.ByteOrder
}

// DecodedFrame holds protocol-level hints extracted from the ESB payload.
type DecodedFrame struct {
	Kind    string `json:"kind"`
	Summary string `json:"summary"`
	SubIdx  int    `json:"sub_idx,omitempty"`
	DirType string `json:"dir_type,omitempty"`
	Seq     *uint8 `json:"seq,omitempty"`
	Ack     *uint8 `json:"ack,omitempty"`
}

// Packet represents a single parsed 2.4 GHz ESB / ShockBurst capture packet.
type Packet struct {
	ID           uint64       `json:"id"`
	TimestampSec uint32       `json:"ts_sec"`
	TimestampUs  uint32       `json:"ts_usec"`
	Timestamp    float64      `json:"timestamp"`
	ReceivedAt   time.Time    `json:"received_at"`
	Version      uint8        `json:"version"`
	Channel      uint8        `json:"channel"`
	FreqMHz      int          `json:"freq_mhz"`
	AddrLen      uint8        `json:"addr_len"`
	Flags        uint8        `json:"flags"`
	CRCOK        bool         `json:"crc_ok"`
	IsESB        bool         `json:"is_esb"`
	NoAck        bool         `json:"no_ack"`
	Rate2Mbps    bool         `json:"rate_2mbps"`
	Mode         string       `json:"mode"`
	PID          uint8        `json:"pid"`
	RSSI         int8         `json:"rssi"`
	Noise        int8         `json:"noise"`
	SNR          int          `json:"snr"`
	CRCLen       uint8        `json:"crc_len"`
	CRC          uint16       `json:"crc"`
	PayloadLen   uint16       `json:"payload_len"`
	Address        string       `json:"address"`
	AddrBytes      []byte       `json:"-"`
	Payload        []byte       `json:"-"`
	PayloadHex     string       `json:"payload_hex"`
	DeviceID       string       `json:"device_id,omitempty"`
	Decoded        DecodedFrame `json:"decoded"`
	addrStorage    [6]byte
	payloadStorage [32]byte
}

// MarshalJSON lazily populates PayloadHex only when a Packet is serialized for HTTP/SSE,
// avoiding thousands of unused hex string allocations per second in the ingest hot path.
func (p Packet) MarshalJSON() ([]byte, error) {
	if p.PayloadHex == "" && len(p.Payload) > 0 {
		p.PayloadHex = hex.EncodeToString(p.Payload)
	}
	type packetAlias Packet
	return json.Marshal(packetAlias(p))
}

// Reader reads a streaming PCAP feed of 2.4 GHz ESB packets.
type Reader struct {
	br        *bufio.Reader
	header    GlobalHeader
	nextID    uint64
	rawBuf    [MaxPacketBytes]byte
	addrCache [8]struct {
		key uint64
		str string
	}
	addrCacheNext int
	cachedNow     time.Time
	nowTick       uint32
}

func (r *Reader) formatAddrCached(addr []byte) string {
	n := len(addr)
	if n == 0 || n > 6 {
		return FormatAddr(addr)
	}
	key := uint64(n) << 48
	for i := 0; i < n; i++ {
		key |= uint64(addr[i]) << uint(8*(n-1-i))
	}
	for i := range r.addrCache {
		if r.addrCache[i].key == key {
			return r.addrCache[i].str
		}
	}
	s := FormatAddr(addr)
	r.addrCache[r.addrCacheNext].key = key
	r.addrCache[r.addrCacheNext].str = s
	r.addrCacheNext = (r.addrCacheNext + 1) & 7
	return s
}

// NewReader reads and validates the 24-byte PCAP global header from r.
func NewReader(r io.Reader) (*Reader, error) {
	br := bufio.NewReaderSize(r, 64*1024)
	var hdrBuf [24]byte
	if _, err := io.ReadFull(br, hdrBuf[:]); err != nil {
		return nil, fmt.Errorf("read pcap global header: %w", err)
	}

	rawMagic := binary.LittleEndian.Uint32(hdrBuf[0:4])
	var order binary.ByteOrder
	var nano bool
	switch rawMagic {
	case MagicMicroLE:
		order = binary.LittleEndian
	case MagicMicroBE:
		order = binary.BigEndian
	case MagicNanoLE:
		order = binary.LittleEndian
		nano = true
	case MagicNanoBE:
		order = binary.BigEndian
		nano = true
	default:
		return nil, fmt.Errorf("invalid pcap magic: 0x%08x", rawMagic)
	}

	gh := GlobalHeader{
		Magic:        rawMagic,
		VersionMajor: order.Uint16(hdrBuf[4:6]),
		VersionMinor: order.Uint16(hdrBuf[6:8]),
		ThisZone:     int32(order.Uint32(hdrBuf[8:12])),
		SigFigs:      order.Uint32(hdrBuf[12:16]),
		SnapLen:      order.Uint32(hdrBuf[16:20]),
		LinkType:     order.Uint32(hdrBuf[20:24]),
		NanoSec:      nano,
		ByteOrder:    order,
	}

	return &Reader{
		br:     br,
		header: gh,
	}, nil
}

// Header returns the parsed PCAP global header.
func (r *Reader) Header() GlobalHeader {
	return r.header
}

// Next reads and decodes the next packet from the stream.
func (r *Reader) Next() (*Packet, error) {
	var pktHdr [16]byte
	if _, err := io.ReadFull(r.br, pktHdr[:]); err != nil {
		return nil, err
	}

	bo := r.header.ByteOrder
	tsSec := bo.Uint32(pktHdr[0:4])
	tsSub := bo.Uint32(pktHdr[4:8])
	inclLen := bo.Uint32(pktHdr[8:12])
	if inclLen > MaxPacketBytes {
		return nil, fmt.Errorf("packet length %d exceeds max %d", inclLen, MaxPacketBytes)
	}

	raw := r.rawBuf[:inclLen]
	if _, err := io.ReadFull(r.br, raw); err != nil {
		return nil, err
	}

	r.nextID++
	tsUs := tsSub
	var tsFloat float64
	if r.header.NanoSec {
		tsUs = tsSub / 1000
		tsFloat = float64(tsSec) + float64(tsSub)/1e9
	} else {
		tsFloat = float64(tsSec) + float64(tsSub)/1e6
	}

	pkt, err := parseESBFrameWithFormatter(raw, r.formatAddrCached)
	if err != nil {
		return nil, err
	}
	pkt.ID = r.nextID
	pkt.TimestampSec = tsSec
	pkt.TimestampUs = tsUs
	pkt.Timestamp = tsFloat
	if (r.nowTick&31) == 0 || r.br.Buffered() == 0 || r.cachedNow.IsZero() {
		r.cachedNow = time.Now().UTC()
	}
	r.nowTick++
	pkt.ReceivedAt = r.cachedNow
	return pkt, nil
}

// ParseESBFrame parses the 18-byte DLT_USER0 ESB metadata pseudo-header and payload.
func ParseESBFrame(raw []byte) (*Packet, error) {
	return parseESBFrameWithFormatter(raw, FormatAddr)
}

func parseESBFrameWithFormatter(raw []byte, fmtAddr func([]byte) string) (*Packet, error) {
	if len(raw) < ESBHeaderSize {
		return nil, errors.New("frame shorter than 18-byte ESB header")
	}

	version := raw[0]
	channel := raw[1]
	addrLen := raw[2]
	if addrLen > ESBAddrMax {
		addrLen = ESBAddrMax
	}
	flags := raw[3]
	pid := raw[4]
	rssi := int8(raw[5])
	noise := int8(raw[6])
	rateCode := raw[7]
	crc := binary.LittleEndian.Uint16(raw[8:10])
	payloadLen := binary.LittleEndian.Uint16(raw[10:12])

	availPayload := len(raw) - ESBHeaderSize
	pLen := int(payloadLen)
	if pLen > availPayload {
		pLen = availPayload
	}

	crcLen := uint8(1)
	if (flags & FlagCRC16) != 0 {
		crcLen = 2
	}
	crcOK := true
	isESB := (flags & FlagESB) != 0
	noAck := (flags & FlagNoAck) != 0
	rate2M := rateCode == Rate2Mbps

	mode := ModeName(flags)

	pkt := &Packet{
		Version:    version,
		Channel:    channel,
		FreqMHz:    2400 + int(channel),
		AddrLen:    addrLen,
		Flags:      flags,
		CRCOK:      crcOK,
		IsESB:      isESB,
		NoAck:      noAck,
		Rate2Mbps:  rate2M,
		Mode:       mode,
		PID:        pid,
		RSSI:       rssi,
		Noise:      noise,
		SNR:        int(rssi) - int(noise),
		CRCLen:     crcLen,
		CRC:        crc,
		PayloadLen: uint16(pLen),
	}
	copy(pkt.addrStorage[:addrLen], raw[12:12+int(addrLen)])
	pkt.AddrBytes = pkt.addrStorage[:addrLen]
	pkt.Address = fmtAddr(pkt.AddrBytes)
	if pLen <= len(pkt.payloadStorage) {
		copy(pkt.payloadStorage[:pLen], raw[ESBHeaderSize:ESBHeaderSize+pLen])
		pkt.Payload = pkt.payloadStorage[:pLen]
	} else {
		payload := make([]byte, pLen)
		copy(payload, raw[ESBHeaderSize:ESBHeaderSize+pLen])
		pkt.Payload = payload
	}
	pkt.Decoded = DecodePayload(pkt)
	return pkt, nil
}

// ModeName returns a human-readable radio framing label.
func ModeName(flags uint8) string {
	if (flags & FlagVideo257) != 0 {
		return "ESB Video 257b"
	}
	if (flags & FlagESB) == 0 {
		return "ShockBurst"
	}
	if (flags & FlagNoAck) != 0 {
		return "ESB NO_ACK"
	}
	return "ESB ACK"
}

// FormatAddr formats an address byte slice as colon-separated lowercase hex with minimal allocations.
func FormatAddr(addr []byte) string {
	n := len(addr)
	if n == 0 {
		return ""
	}
	var buf [17]byte // enough for up to 6 bytes ("xx:xx:xx:xx:xx:xx")
	var out []byte
	if n <= 6 {
		out = buf[:n*3-1]
	} else {
		out = make([]byte, n*3-1)
	}
	pos := 0
	for i, b := range addr {
		if i > 0 {
			out[pos] = ':'
			pos++
		}
		out[pos] = hexDigits[b>>4]
		out[pos+1] = hexDigits[b&0x0f]
		pos += 2
	}
	return string(out)
}

// DecodePayload inspects known ESB/ShockBurst payload patterns and returns a structured summary.
func DecodePayload(p *Packet) DecodedFrame {
	pl := p.Payload
	if len(pl) == 0 {
		if p.IsESB && !p.NoAck {
			return DecodedFrame{Kind: "ack", Summary: "ESB Auto-ACK (empty payload)"}
		}
		return DecodedFrame{Kind: "empty", Summary: "Empty payload"}
	}

	// 32-byte video/audio streaming packet:
	// - Patched sniffer (flags & FlagVideo257 != 0, e.g. 0x33): pl[0]=seq, pl[1:32]=byte-aligned 31B data.
	// - Legacy 256-bit ShockBurst (!IsESB, flags=0x11): shifted right 1 bit, bit 0 of byte 31 in CRC[15].
	if len(pl) == 32 && ((p.Flags&FlagVideo257) != 0 || !p.IsESB) {
		seq := pl[0]
		shifted := pl[1:]
		var tmp [32]byte
		if (p.Flags&FlagVideo257) == 0 && (pl[0]&0x80) != 0 {
			lb := byte((p.CRC >> 15) & 1)
			for i := 0; i < 32; i++ {
				nxt := lb
				if i < 31 {
					nxt = pl[i+1] >> 7
				}
				tmp[i] = (pl[i] << 1) | nxt
			}
			seq = tmp[0]
			shifted = tmp[1:]
		}
		if len(shifted) >= 10 && shifted[0] == 0x5a && shifted[1] == 0x5a && shifted[2] == 0x5a && shifted[3] == 0x5a {
			return DecodedFrame{
				Kind:    "video_start",
				Summary: fmt.Sprintf("JPEG Frame Start (5A5A5A5A) | Q=0x%02x | Seq 0x%02x", shifted[4], seq),
				Seq:     &byteTable[seq],
			}
		}
		if len(shifted) >= 4 && shifted[0] == 0xa5 && shifted[1] == 0xa5 && shifted[2] == 0xa5 && shifted[3] == 0xa5 {
			return DecodedFrame{
				Kind:    "audio_burst",
				Summary: audioBurstSummaries[seq],
				Seq:     &byteTable[seq],
			}
		}
		for i := 0; i < len(shifted)-1; i++ {
			if shifted[i] == 0xff {
				b1 := shifted[i+1]
				if b1 == 0xd9 {
					return DecodedFrame{
						Kind:    "video_eoi",
						Summary: videoEOISummaries[seq],
						Seq:     &byteTable[seq],
					}
				}
				if b1 >= 0xd0 && b1 <= 0xd7 {
					return DecodedFrame{
						Kind:    "video_rst",
						Summary: videoRstSummaries[b1-0xd0][seq],
						Seq:     &byteTable[seq],
					}
				}
			}
		}
		return DecodedFrame{
			Kind:    "video_burst",
			Summary: videoBurstSummaries[seq],
			Seq:     &byteTable[seq],
		}
	}

	// FHSS 31-byte sub-framed stream (sub-frame header byte where hi + lo == 0x0f: 0x0f, 0x1e, 0x2d, 0x3c).
	if p.IsESB && p.NoAck && len(pl) >= 24 {
		b0 := pl[0]
		hi := int(b0 >> 4)
		lo := int(b0 & 0x0f)
		if hi+lo == 0x0f && hi <= 7 {
			// Check for A5A5 sync + complemented direction/type header on sub-frame 0.
			if hi == 0 && len(pl) >= 10 && pl[1] == 0xa5 && pl[2] == 0xa5 && (pl[3]^pl[5]) == 0xff && (pl[4]^pl[6]) == 0xff {
				dirWord := fmt.Sprintf("0x%02x%02x", pl[3], pl[4])
				seq := pl[8]
				ack := pl[9]
				return DecodedFrame{
					Kind:    "fhss_sync",
					Summary: fmt.Sprintf("Subframe 0 (Sync A5A5) | Dir %s | Seq 0x%02x Ack 0x%02x", dirWord, seq, ack),
					SubIdx:  0,
					DirType: dirWord,
					Seq:     &byteTable[seq],
					Ack:     &byteTable[ack],
				}
			}
			// Check for 0x5A end-of-frame padding.
			if isAllByte(pl[1:], 0x5a) {
				return DecodedFrame{
					Kind:    "fhss_pad",
					Summary: fmt.Sprintf("Subframe %d | End-of-Frame Padding (0x5a)", hi),
					SubIdx:  hi,
				}
			}
			return DecodedFrame{
				Kind:    "fhss_data",
				Summary: fmt.Sprintf("Subframe %d | Media/Control Payload (%d B)", hi, len(pl)-1),
				SubIdx:  hi,
			}
		}
	}

	// Logitech Unifying / HID-style small Auto-ACK packets.
	if p.IsESB && !p.NoAck && len(pl) <= 16 {
		if len(pl) == 5 && pl[0] == 0x00 && pl[1] == 0x40 {
			return DecodedFrame{Kind: "hid_keepalive", Summary: "HID Keepalive (Logitech-style)"}
		}
		if len(pl) == 10 && pl[0] == 0x00 && pl[1] == 0xc2 {
			return DecodedFrame{Kind: "hid_mouse", Summary: "HID Mouse Movement Report"}
		}
		if len(pl) == 10 && pl[0] == 0x00 && pl[1] == 0x4f {
			return DecodedFrame{Kind: "hid_report", Summary: "HID Control/Button Report"}
		}
		return DecodedFrame{Kind: "hid_other", Summary: fmt.Sprintf("ESB ACK Control (%d B)", len(pl))}
	}

	return DecodedFrame{
		Kind:    "raw",
		Summary: fmt.Sprintf("%s | %d B payload", p.Mode, len(pl)),
	}
}

func isAllByte(b []byte, v byte) bool {
	if len(b) == 0 {
		return false
	}
	for _, x := range b {
		if x != v {
			return false
		}
	}
	return true
}
