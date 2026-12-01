package classifier

import (
	"fmt"
	"math"
	"math/bits"
	"sort"
	"sync"
	"time"

	"esb-monitor/internal/pcap"
)

const (
	CategoryVideoTX = "video_tx"
	CategoryHID     = "hid"
	CategoryOther   = "other"
	CategoryNoise   = "noise"

	defaultDeviceRingSize = 200
	defaultRateWindow     = 5 * time.Second
	defaultHistoryPoints  = 60
	rateBucketMs          = 100
	rateBucketCount       = 50 // 50 * 100ms = 5.0 seconds sliding window
	minVideoTXPeakPPS     = 12.0
	hexDigits             = "0123456789abcdef"
)

// Config tunes the video-transmitter classification filter.
type Config struct {
	MinPackets    int // Minimum packets before classifying a device (filters CRC noise).
	MinPayloadLen int // Minimum payload bytes considered "large / video-like" (default 24).
	MinConfidence int // Minimum score (0..100) to classify as CategoryVideoTX (default 50).
}

// DefaultConfig returns well-calibrated thresholds for nRF24/Si24R1/BK2425 ESB video transmitters.
func DefaultConfig() Config {
	return Config{
		MinPackets:    5,
		MinPayloadLen: 24,
		MinConfidence: 50,
	}
}

// PeerCluster represents a distinct signal-strength peer sharing the same logical device group
// (for example, a camera TX at -74 dBm and a monitor RX at -43 dBm on a bidirectional FHSS link).
type PeerCluster struct {
	Label       string  `json:"label"`
	PacketCount uint64  `json:"packet_count"`
	AvgRSSI     float64 `json:"avg_rssi"`
	MinRSSI     int8    `json:"min_rssi"`
	MaxRSSI     int8    `json:"max_rssi"`
	DirTypes    []string `json:"dir_types,omitempty"`
}

// DeviceSummary is the JSON-serializable snapshot of a tracked RF device group.
type DeviceSummary struct {
	ID              string         `json:"id"`
	DisplayAddr     string         `json:"display_addr"`
	Addresses       []string       `json:"addresses"`
	AddrLen         uint8          `json:"addr_len"`
	Category        string         `json:"category"`
	Confidence      int            `json:"confidence"`
	IsVideoTX       bool           `json:"is_video_tx"`
	Reasons         []string       `json:"reasons"`
	ActiveMode      string         `json:"active_mode"`
	TotalPackets    uint64         `json:"total_packets"`
	TotalBytes      uint64         `json:"total_bytes"`
	PacketsPerSec   float64        `json:"packets_per_sec"`
	BytesPerSec     float64        `json:"bytes_per_sec"`
	PeakPPS         float64        `json:"peak_pps"`
	AvgPayloadLen   float64        `json:"avg_payload_len"`
	MaxPayloadLen   uint16         `json:"max_payload_len"`
	LargePayloadPct float64        `json:"large_payload_pct"`
	NoAckOrSBPct    float64        `json:"no_ack_or_sb_pct"`
	Channels        []int          `json:"channels"`
	ChannelCounts   map[uint8]uint64 `json:"channel_counts"`
	CurrentChannel  uint8          `json:"current_channel"`
	CurrentFreqMHz  int            `json:"current_freq_mhz"`
	MinRSSI         int8           `json:"min_rssi"`
	AvgRSSI         float64        `json:"avg_rssi"`
	MaxRSSI         int8           `json:"max_rssi"`
	AvgNoise        float64        `json:"avg_noise"`
	AvgSNR          float64        `json:"avg_snr"`
	ModeCounts      map[string]uint64 `json:"mode_counts"`
	Peers           []PeerCluster  `json:"peers"`
	FirstSeen       time.Time      `json:"first_seen"`
	LastSeen        time.Time      `json:"last_seen"`
}

// ThroughputPoint captures a 1-second aggregate sample for sparklines/charts.
type ThroughputPoint struct {
	Timestamp     int64   `json:"ts"`
	MatchedPPS    float64 `json:"matched_pps"`
	MatchedKBps   float64 `json:"matched_kbps"`
	FilteredPPS   float64 `json:"filtered_pps"`
}

// StatsSnapshot holds global tracker metrics.
type StatsSnapshot struct {
	TotalPackets        uint64            `json:"total_packets"`
	MatchedPackets      uint64            `json:"matched_packets"`
	FilteredPackets     uint64            `json:"filtered_packets"`
	MatchedBytes        uint64            `json:"matched_bytes"`
	VideoTXDevices      int               `json:"video_tx_devices"`
	FilteredHIDDevices  int               `json:"filtered_hid_devices"`
	FilteredOtherCount  int               `json:"filtered_other_devices"`
	FilteredNoiseCount  int               `json:"filtered_noise_devices"`
	ChannelActivity     map[uint8]uint64  `json:"channel_activity"` // video_tx packets per channel
	History             []ThroughputPoint `json:"history"`
}

type rateBucket struct {
	tick  int64
	pkts  uint32
	bytes uint32
}

type rateWindow struct {
	buckets    [rateBucketCount]rateBucket
	lastTick   int64
	totalPkts  uint64
	totalBytes uint64
}

func (w *rateWindow) advance(curTick int64) {
	if w.lastTick == 0 {
		w.lastTick = curTick
		return
	}
	if curTick <= w.lastTick {
		return
	}
	diff := curTick - w.lastTick
	if diff >= rateBucketCount {
		w.buckets = [rateBucketCount]rateBucket{}
		w.totalPkts = 0
		w.totalBytes = 0
		w.lastTick = curTick
		return
	}
	for t := w.lastTick + 1; t <= curTick; t++ {
		idx := int(t % rateBucketCount)
		b := &w.buckets[idx]
		if b.tick != 0 && b.tick <= curTick-rateBucketCount {
			w.totalPkts -= uint64(b.pkts)
			w.totalBytes -= uint64(b.bytes)
			*b = rateBucket{}
		}
	}
	w.lastTick = curTick
}

func (w *rateWindow) add(now time.Time, payloadBytes int) {
	tick := now.UnixMilli() / rateBucketMs
	if tick == 0 {
		tick = 1
	}
	w.advance(tick)
	idx := int(tick % rateBucketCount)
	b := &w.buckets[idx]
	if b.tick != tick {
		if b.tick != 0 {
			w.totalPkts -= uint64(b.pkts)
			w.totalBytes -= uint64(b.bytes)
		}
		b.tick = tick
		b.pkts = 0
		b.bytes = 0
	}
	b.pkts++
	b.bytes += uint32(payloadBytes)
	w.totalPkts++
	w.totalBytes += uint64(payloadBytes)
}

func (w *rateWindow) rates(now, firstSeen time.Time) (pps float64, bps float64) {
	curTick := now.UnixMilli() / rateBucketMs
	if curTick == 0 {
		curTick = 1
	}
	cutoffTick := curTick - rateBucketCount + 1
	var count, bytes uint64
	if curTick <= w.lastTick {
		count = w.totalPkts
		bytes = w.totalBytes
	} else {
		for i := 0; i < rateBucketCount; i++ {
			b := w.buckets[i]
			if b.tick >= cutoffTick && b.tick <= curTick {
				count += uint64(b.pkts)
				bytes += uint64(b.bytes)
			}
		}
	}
	if count == 0 {
		return 0, 0
	}
	span := now.Sub(firstSeen).Seconds()
	if span < 0.5 {
		span = 0.5
	}
	if span > defaultRateWindow.Seconds() {
		span = defaultRateWindow.Seconds()
	}
	return float64(count) / span, float64(bytes) / span
}

type deviceState struct {
	id         string
	addrLen    uint8
	rawAddr    [6]byte
	addrSet    map[string]struct{}
	pipeMask   uint8 // fast 4-bit seen mask for 5-byte /38 pipe addresses
	firstSeen  time.Time
	lastSeen   time.Time
	lastStream float64

	totalPackets uint64
	totalBytes   uint64
	largePkts    uint64
	noAckOrSB    uint64
	emptyAckPkts uint64
	fhssFramePkt uint64
	sbVideoPkt   uint64
	hidPkts      uint64
	maxPayload   uint16

	rssiSum   int64
	noiseSum  int64
	minRSSI   int8
	maxRSSI   int8
	rssiHist  [128]uint64 // indexed by -rssi (0..-127 dBm)

	// Per-peer dir types (weak vs strong RSSI split when bimodal)
	weakDirTypes   map[string]struct{}
	strongDirTypes map[string]struct{}

	channelCounts  map[uint8]uint64
	currentChannel uint8
	modeCounts     map[string]uint64
	lastMode       string

	// O(1) sliding rate window for live PPS / Bps
	window  rateWindow
	peakPPS float64

	// O(1) circular ring buffer of recent packets
	recent      [defaultDeviceRingSize]*pcap.Packet
	recentHead  int
	recentCount int

	// Cached classification (reasons strings built lazily in Snapshot)
	category   string
	confidence int
	ghostOf    string // non-empty if suppressed as a preamble-shift ghost of a dominant video TX
}

// Tracker ingests parsed ESB packets, groups multi-pipe devices, classifies video transmitters,
// and exposes thread-safe snapshots for the HTTP API and SSE broadcasters.
type Tracker struct {
	mu           sync.RWMutex
	cfg          Config
	devices      map[string]*deviceState
	devicesByKey map[uint64]*deviceState

	totalPackets    uint64
	matchedPackets  uint64
	filteredPackets uint64
	matchedBytes    uint64

	channelActivity map[uint8]uint64

	// Per-second rolling counters for history chart
	curSec          int64
	curMatchedPkts  uint64
	curMatchedBytes uint64
	curFilteredPkts uint64
	history         []ThroughputPoint
}

// NewTracker creates a new ESB device tracker with the provided Config.
func NewTracker(cfg Config) *Tracker {
	if cfg.MinPackets <= 0 {
		cfg.MinPackets = 5
	}
	if cfg.MinPayloadLen <= 0 {
		cfg.MinPayloadLen = 24
	}
	if cfg.MinConfidence <= 0 {
		cfg.MinConfidence = 50
	}
	return &Tracker{
		cfg:             cfg,
		devices:         make(map[string]*deviceState),
		devicesByKey:    make(map[uint64]*deviceState),
		channelActivity: make(map[uint8]uint64),
		history:         make([]ThroughputPoint, 0, defaultHistoryPoints),
	}
}

func packDeviceKey(addr []byte) uint64 {
	n := len(addr)
	if n > 6 {
		n = 6
	}
	key := uint64(n) << 48
	for i := 0; i < n; i++ {
		b := addr[i]
		if n == 5 && i == 4 {
			b &= 0xfc
		}
		key |= uint64(b) << uint(8*(n-1-i))
	}
	return key
}

// DeviceGroupKey computes the logical device identifier for an ESB address.
// For 5-byte addresses, addresses sharing the first 4 bytes and top 6 bits of byte 4
// (a /38 mask, e.g. 56:95:a9:a9:cc..cf) are grouped together, because nRF24/Si24R1/BK2425
// video transmitters commonly rotate a 2-bit counter in the address LSB across 4 pipes.
func DeviceGroupKey(addr []byte) string {
	if len(addr) == 5 {
		var buf [17]byte
		buf[0] = hexDigits[addr[0]>>4]
		buf[1] = hexDigits[addr[0]&0x0f]
		buf[2] = ':'
		buf[3] = hexDigits[addr[1]>>4]
		buf[4] = hexDigits[addr[1]&0x0f]
		buf[5] = ':'
		buf[6] = hexDigits[addr[2]>>4]
		buf[7] = hexDigits[addr[2]&0x0f]
		buf[8] = ':'
		buf[9] = hexDigits[addr[3]>>4]
		buf[10] = hexDigits[addr[3]&0x0f]
		buf[11] = ':'
		base := addr[4] & 0xfc
		buf[12] = hexDigits[base>>4]
		buf[13] = hexDigits[base&0x0f]
		buf[14] = '/'
		buf[15] = '3'
		buf[16] = '8'
		return string(buf[:])
	}
	return pcap.FormatAddr(addr)
}

// Ingest updates device state with a new packet and returns true if the packet belongs
// to a classified video transmitter device.
func (t *Tracker) Ingest(pkt *pcap.Packet) bool {
	t.mu.Lock()
	defer t.mu.Unlock()

	now := pkt.ReceivedAt
	if now.IsZero() {
		now = time.Now().UTC()
		pkt.ReceivedAt = now
	}

	key := packDeviceKey(pkt.AddrBytes)
	dev, ok := t.devicesByKey[key]
	if !ok {
		devID := DeviceGroupKey(pkt.AddrBytes)
		dev = &deviceState{
			id:             devID,
			addrLen:        pkt.AddrLen,
			addrSet:        make(map[string]struct{}),
			firstSeen:      now,
			minRSSI:        pkt.RSSI,
			maxRSSI:        pkt.RSSI,
			weakDirTypes:   make(map[string]struct{}),
			strongDirTypes: make(map[string]struct{}),
			channelCounts:  make(map[uint8]uint64),
			modeCounts:     make(map[string]uint64),
			category:       CategoryNoise,
		}
		copy(dev.rawAddr[:], pkt.AddrBytes)
		t.devices[devID] = dev
		t.devicesByKey[key] = dev
	}
	pkt.DeviceID = dev.id

	newTrait := false
	if len(pkt.AddrBytes) == 5 {
		bit := uint8(1 << (pkt.AddrBytes[4] & 0x03))
		if (dev.pipeMask & bit) == 0 {
			dev.pipeMask |= bit
			dev.addrSet[pkt.Address] = struct{}{}
			newTrait = true
		}
	} else if _, seen := dev.addrSet[pkt.Address]; !seen {
		dev.addrSet[pkt.Address] = struct{}{}
		newTrait = true
	}

	dev.lastSeen = now
	dev.lastStream = pkt.Timestamp
	dev.totalPackets++
	dev.totalBytes += uint64(pkt.PayloadLen)
	if pkt.PayloadLen > dev.maxPayload {
		dev.maxPayload = pkt.PayloadLen
	}
	if int(pkt.PayloadLen) >= t.cfg.MinPayloadLen {
		dev.largePkts++
	}
	if !pkt.IsESB || pkt.NoAck || (pkt.Flags&pcap.FlagVideo257) != 0 {
		dev.noAckOrSB++
	}
	if pkt.IsESB && !pkt.NoAck && pkt.PayloadLen == 0 {
		dev.emptyAckPkts++
	}
	switch pkt.Decoded.Kind {
	case "fhss_sync", "fhss_pad", "fhss_data":
		dev.fhssFramePkt++
	case "video_burst", "video_start", "video_rst", "video_eoi":
		dev.sbVideoPkt++
	case "hid_keepalive", "hid_mouse", "hid_report":
		dev.hidPkts++
	}

	dev.rssiSum += int64(pkt.RSSI)
	dev.noiseSum += int64(pkt.Noise)
	if pkt.RSSI < dev.minRSSI {
		dev.minRSSI = pkt.RSSI
	}
	if pkt.RSSI > dev.maxRSSI {
		dev.maxRSSI = pkt.RSSI
	}
	idx := -int(pkt.RSSI)
	if idx >= 0 && idx < len(dev.rssiHist) {
		dev.rssiHist[idx]++
	}
	if pkt.Decoded.DirType != "" {
		if pkt.RSSI < -58 {
			dev.weakDirTypes[pkt.Decoded.DirType] = struct{}{}
		} else {
			dev.strongDirTypes[pkt.Decoded.DirType] = struct{}{}
		}
	}

	if dev.channelCounts[pkt.Channel] == 0 {
		newTrait = true
	}
	dev.channelCounts[pkt.Channel]++
	dev.currentChannel = pkt.Channel
	dev.modeCounts[pkt.Mode]++
	dev.lastMode = pkt.Mode

	// O(1) sliding rate window update
	dev.window.add(now, int(pkt.PayloadLen))
	pps, _ := dev.window.rates(now, dev.firstSeen)
	if pps > dev.peakPPS {
		dev.peakPPS = pps
	}

	// O(1) circular ring buffer insert
	dev.recent[dev.recentHead] = pkt
	dev.recentHead = (dev.recentHead + 1) % defaultDeviceRingSize
	if dev.recentCount < defaultDeviceRingSize {
		dev.recentCount++
	}

	// Re-evaluate classification (fast zero-alloc path; throttled once established as video TX)
	if newTrait || dev.category != CategoryVideoTX || dev.totalPackets <= uint64(t.cfg.MinPackets+2) || (dev.totalPackets&31) == 0 {
		t.classifyLocked(dev, pps)
	}

	// Update global counters & history bucket
	t.totalPackets++
	sec := now.Unix()
	t.rollHistoryLocked(sec)

	isVideo := dev.category == CategoryVideoTX
	if isVideo {
		t.matchedPackets++
		t.matchedBytes += uint64(pkt.PayloadLen)
		t.channelActivity[pkt.Channel]++
		t.curMatchedPkts++
		t.curMatchedBytes += uint64(pkt.PayloadLen)
	} else {
		t.filteredPackets++
		t.curFilteredPkts++
	}
	return isVideo
}

func (t *Tracker) rollHistoryLocked(sec int64) {
	if t.curSec == 0 {
		t.curSec = sec
		return
	}
	if sec <= t.curSec {
		return
	}
	t.history = append(t.history, ThroughputPoint{
		Timestamp:   t.curSec,
		MatchedPPS:  float64(t.curMatchedPkts),
		MatchedKBps: float64(t.curMatchedBytes) / 1024.0,
		FilteredPPS: float64(t.curFilteredPkts),
	})
	// Fill small gaps up to 5 seconds if idle
	gap := sec - t.curSec - 1
	if gap > 5 {
		gap = 5
	}
	for i := int64(1); i <= gap; i++ {
		t.history = append(t.history, ThroughputPoint{
			Timestamp: t.curSec + i,
		})
	}
	if len(t.history) > defaultHistoryPoints {
		t.history = t.history[len(t.history)-defaultHistoryPoints:]
	}
	t.curSec = sec
	t.curMatchedPkts = 0
	t.curMatchedBytes = 0
	t.curFilteredPkts = 0
}

func (t *Tracker) classifyLocked(dev *deviceState, pps float64) {
	if int(dev.totalPackets) < t.cfg.MinPackets {
		dev.category = CategoryNoise
		dev.confidence = 0
		dev.ghostOf = ""
		return
	}

	// Suppress preamble-shift ghost aliases of any much higher-rate active video transmitter
	// (e.g. 56:95:a9:a9:cc..cf >> 1..8 -> ab:4a:54:d4:e6, ab:4a:d4:d4:e6, 55:a5:6a:6a:73, 55:a5:6a).
	if parent := t.findGhostParentLocked(dev); parent != "" {
		dev.category = CategoryNoise
		dev.confidence = 0
		dev.ghostOf = parent
		return
	}
	dev.ghostOf = ""

	total := float64(dev.totalPackets)
	largeRatio := float64(dev.largePkts) / total
	noAckOrSBRatio := float64(dev.noAckOrSB) / total
	hidRatio := float64(dev.hidPkts+dev.emptyAckPkts) / total
	avgPayload := float64(dev.totalBytes) / total
	effPPS := math.Max(pps, dev.peakPPS)

	// Hard exclusion for Auto-ACK low-payload HID / peripheral traffic (e.g. Logitech Unifying mouse/keyboard).
	if noAckOrSBRatio < 0.25 && avgPayload < 16 && (hidRatio > 0.3 || dev.emptyAckPkts > 0) {
		dev.category = CategoryHID
		dev.confidence = 0
		return
	}

	score := 0
	if largeRatio >= 0.55 || (dev.sbVideoPkt >= 5 && largeRatio >= 0.35) {
		score += 35
	} else if largeRatio >= 0.30 {
		score += 15
	}
	if noAckOrSBRatio >= 0.70 {
		score += 30
	}
	if len(dev.channelCounts) >= 3 {
		score += 15
	}
	if len(dev.addrSet) >= 2 {
		score += 15
	}
	if effPPS >= 20 {
		score += 10
	}
	if dev.sbVideoPkt > 0 {
		score += 15
	} else if float64(dev.fhssFramePkt)/total >= 0.50 {
		score += 10
	}
	if score > 100 {
		score = 100
	}

	dev.confidence = score
	if score >= t.cfg.MinConfidence && effPPS >= minVideoTXPeakPPS {
		dev.category = CategoryVideoTX
	} else if noAckOrSBRatio < 0.25 && avgPayload < 16 {
		dev.category = CategoryHID
	} else {
		dev.category = CategoryOther
	}
}

func (t *Tracker) findGhostParentLocked(dev *deviceState) string {
	if dev.addrLen < 3 || dev.addrLen > 5 {
		return ""
	}
	cand := dev.rawAddr[:dev.addrLen]
	for _, other := range t.devices {
		if other == dev || other.category != CategoryVideoTX || other.addrLen != 5 {
			continue
		}
		// Only suppress lower-volume ghosts (<10% of the dominant TX's traffic, and dominant has >=20 pkts)
		if other.totalPackets < 20 || dev.totalPackets*10 >= other.totalPackets {
			continue
		}
		if isPreambleShiftGhost(cand, other.rawAddr[:5]) {
			return other.id
		}
	}
	return ""
}

// isPreambleShiftGhost returns true if cand (3..5 bytes) matches a 1..8-bit right shift of
// (0x55 || primary) or (0xAA || primary) with at most 1 bit error (covering preamble-lock slips
// and 3B/4B truncated matches caused by periodic 0101.../1010... ESB preambles).
func isPreambleShiftGhost(cand, primary []byte) bool {
	if len(primary) != 5 || len(cand) < 3 || len(cand) > 5 {
		return false
	}
	var candVal uint64
	for _, b := range cand {
		candVal = (candVal << 8) | uint64(b)
	}

	var preambles = [2]byte{0x55, 0xaa}
	for _, pre := range preambles {
		stream := (uint64(pre) << 48) | (uint64(pre) << 40) |
			(uint64(primary[0]) << 32) | (uint64(primary[1]) << 24) |
			(uint64(primary[2]) << 16) | (uint64(primary[3]) << 8) |
			uint64(primary[4])
		for shift := uint(1); shift <= 8; shift++ {
			shifted5 := (stream >> shift) & 0xFFFFFFFFFF
			var target uint64
			var ignoreMask uint64
			switch len(cand) {
			case 5:
				target = shifted5
				// Ignore rotating /38 2-bit pipe LSBs that survive a 1-bit shift
				if shift == 1 {
					ignoreMask = 0x01
				}
			case 4:
				target = shifted5 >> 8
			case 3:
				target = shifted5 >> 16
			}
			diff := (candVal ^ target) &^ ignoreMask
			if bits.OnesCount64(diff) <= 1 {
				return true
			}
		}
	}
	return false
}

func buildReasons(dev *deviceState, cfg Config, pps float64) []string {
	if dev.ghostOf != "" {
		return []string{fmt.Sprintf("Preamble-shift ghost alias of %s", dev.ghostOf)}
	}
	if int(dev.totalPackets) < cfg.MinPackets {
		return []string{fmt.Sprintf("Insufficient packets (%d < %d)", dev.totalPackets, cfg.MinPackets)}
	}
	total := float64(dev.totalPackets)
	largeRatio := float64(dev.largePkts) / total
	noAckOrSBRatio := float64(dev.noAckOrSB) / total
	hidRatio := float64(dev.hidPkts+dev.emptyAckPkts) / total
	avgPayload := float64(dev.totalBytes) / total
	effPPS := math.Max(pps, dev.peakPPS)

	if noAckOrSBRatio < 0.25 && avgPayload < 16 && (hidRatio > 0.3 || dev.emptyAckPkts > 0) {
		return []string{
			fmt.Sprintf("ESB Auto-ACK peripheral (avg %.1f B payload, %d ACKs)", avgPayload, dev.emptyAckPkts),
		}
	}

	reasons := make([]string, 0, 7)
	if largeRatio >= 0.55 || (dev.sbVideoPkt >= 5 && largeRatio >= 0.35) {
		reasons = append(reasons, fmt.Sprintf("Near-MTU payloads (%.0f%% >= %dB, avg %.1fB)", largeRatio*100, cfg.MinPayloadLen, avgPayload))
	} else if largeRatio >= 0.30 {
		reasons = append(reasons, fmt.Sprintf("Mixed large payloads (%.0f%% >= %dB)", largeRatio*100, cfg.MinPayloadLen))
	}
	if noAckOrSBRatio >= 0.70 {
		reasons = append(reasons, fmt.Sprintf("Unidirectional/TDD NO_ACK or ShockBurst (%.0f%%)", noAckOrSBRatio*100))
	}
	if len(dev.channelCounts) >= 3 {
		reasons = append(reasons, fmt.Sprintf("FHSS hopping across %d channels", len(dev.channelCounts)))
	}
	if len(dev.addrSet) >= 2 {
		reasons = append(reasons, fmt.Sprintf("Multi-pipe address rotation (%d pipes)", len(dev.addrSet)))
	}
	if effPPS >= 20 {
		reasons = append(reasons, fmt.Sprintf("High packet rate (peak %.0f pkt/s)", effPPS))
	} else if effPPS < minVideoTXPeakPPS {
		reasons = append(reasons, fmt.Sprintf("Low packet rate (peak %.1f pkt/s < %.0f required for video TX)", effPPS, minVideoTXPeakPPS))
	}
	if dev.sbVideoPkt > 0 {
		reasons = append(reasons, fmt.Sprintf("ShockBurst 32B video bursts (%d pkts)", dev.sbVideoPkt))
	} else if float64(dev.fhssFramePkt)/total >= 0.50 {
		reasons = append(reasons, "Sub-framed 0x0f/1e/2d/3c media stream")
	}
	return reasons
}

// Snapshot returns current global statistics and device summaries.
// If includeAll is false, only classified video transmitter devices are returned.
func (t *Tracker) Snapshot(includeAll bool) (StatsSnapshot, []DeviceSummary) {
	t.mu.RLock()
	defer t.mu.RUnlock()

	now := time.Now().UTC()
	stats := StatsSnapshot{
		TotalPackets:    t.totalPackets,
		MatchedPackets:  t.matchedPackets,
		FilteredPackets: t.filteredPackets,
		MatchedBytes:    t.matchedBytes,
		ChannelActivity: make(map[uint8]uint64, len(t.channelActivity)),
		History:         make([]ThroughputPoint, len(t.history)),
	}
	for ch, cnt := range t.channelActivity {
		stats.ChannelActivity[ch] = cnt
	}
	copy(stats.History, t.history)

	out := make([]DeviceSummary, 0, len(t.devices))
	for _, dev := range t.devices {
		switch dev.category {
		case CategoryVideoTX:
			stats.VideoTXDevices++
		case CategoryHID:
			stats.FilteredHIDDevices++
		case CategoryOther:
			stats.FilteredOtherCount++
		default:
			stats.FilteredNoiseCount++
		}

		if !includeAll && dev.category != CategoryVideoTX {
			continue
		}
		// Even when includeAll is true, hide isolated 1-2 packet CRC noise unless >= 3 packets
		if includeAll && dev.category == CategoryNoise && dev.totalPackets < 3 {
			continue
		}
		out = append(out, buildDeviceSummary(dev, t.cfg, now))
	}

	sort.Slice(out, func(i, j int) bool {
		if out[i].IsVideoTX != out[j].IsVideoTX {
			return out[i].IsVideoTX
		}
		if out[i].TotalPackets != out[j].TotalPackets {
			return out[i].TotalPackets > out[j].TotalPackets
		}
		return out[i].ID < out[j].ID
	})

	return stats, out
}

// DevicePackets returns recent packets captured for a given device ID (newest first).
func (t *Tracker) DevicePackets(deviceID string, limit int) []*pcap.Packet {
	t.mu.RLock()
	defer t.mu.RUnlock()

	dev, ok := t.devices[deviceID]
	if !ok {
		return nil
	}
	n := dev.recentCount
	if limit > 0 && limit < n {
		n = limit
	}
	res := make([]*pcap.Packet, 0, n)
	for i := 0; i < n; i++ {
		idx := (dev.recentHead - 1 - i + defaultDeviceRingSize) % defaultDeviceRingSize
		res = append(res, dev.recent[idx])
	}
	return res
}

// Reset clears all tracked devices and statistics.
func (t *Tracker) Reset() {
	t.mu.Lock()
	defer t.mu.Unlock()
	t.devices = make(map[string]*deviceState)
	t.devicesByKey = make(map[uint64]*deviceState)
	t.totalPackets = 0
	t.matchedPackets = 0
	t.filteredPackets = 0
	t.matchedBytes = 0
	t.channelActivity = make(map[uint8]uint64)
	t.curSec = 0
	t.curMatchedPkts = 0
	t.curMatchedBytes = 0
	t.curFilteredPkts = 0
	t.history = t.history[:0]
}

func buildDeviceSummary(dev *deviceState, cfg Config, now time.Time) DeviceSummary {
	addrs := make([]string, 0, len(dev.addrSet))
	for a := range dev.addrSet {
		addrs = append(addrs, a)
	}
	sort.Strings(addrs)

	displayAddr := dev.id
	if len(addrs) == 1 {
		displayAddr = addrs[0]
	} else if len(addrs) > 1 && dev.addrLen == 5 {
		first := addrs[0]
		last := addrs[len(addrs)-1]
		if len(first) == 14 && len(last) == 14 {
			displayAddr = first + ".." + last[12:]
		}
	}

	chs := make([]int, 0, len(dev.channelCounts))
	chMap := make(map[uint8]uint64, len(dev.channelCounts))
	for ch, cnt := range dev.channelCounts {
		chs = append(chs, int(ch))
		chMap[ch] = cnt
	}
	sort.Ints(chs)

	modeMap := make(map[string]uint64, len(dev.modeCounts))
	for k, v := range dev.modeCounts {
		modeMap[k] = v
	}

	pps, bps := dev.window.rates(now, dev.firstSeen)
	total := float64(dev.totalPackets)
	avgRSSI := float64(dev.rssiSum) / total
	avgNoise := float64(dev.noiseSum) / total

	activeMode := dev.lastMode
	if dev.sbVideoPkt > 0 && (dev.lastMode == "ShockBurst" || dev.lastMode == "ESB Video 257b") {
		activeMode = "Live JPEG Video Stream"
	} else if dev.fhssFramePkt > 0 && dev.lastMode == "ESB NO_ACK" {
		activeMode = "FHSS Stream (ESB NO_ACK)"
	}

	reasons := buildReasons(dev, cfg, pps)

	return DeviceSummary{
		ID:              dev.id,
		DisplayAddr:     displayAddr,
		Addresses:       addrs,
		AddrLen:         dev.addrLen,
		Category:        dev.category,
		Confidence:      dev.confidence,
		IsVideoTX:       dev.category == CategoryVideoTX,
		Reasons:         reasons,
		ActiveMode:      activeMode,
		TotalPackets:    dev.totalPackets,
		TotalBytes:      dev.totalBytes,
		PacketsPerSec:   math.Round(pps*10) / 10,
		BytesPerSec:     math.Round(bps*10) / 10,
		PeakPPS:         math.Round(dev.peakPPS*10) / 10,
		AvgPayloadLen:   math.Round((float64(dev.totalBytes)/total)*10) / 10,
		MaxPayloadLen:   dev.maxPayload,
		LargePayloadPct: math.Round((float64(dev.largePkts)/total)*1000) / 10,
		NoAckOrSBPct:    math.Round((float64(dev.noAckOrSB)/total)*1000) / 10,
		Channels:        chs,
		ChannelCounts:   chMap,
		CurrentChannel:  dev.currentChannel,
		CurrentFreqMHz:  2400 + int(dev.currentChannel),
		MinRSSI:         dev.minRSSI,
		AvgRSSI:         math.Round(avgRSSI*10) / 10,
		MaxRSSI:         dev.maxRSSI,
		AvgNoise:        math.Round(avgNoise*10) / 10,
		AvgSNR:          math.Round((avgRSSI-avgNoise)*10) / 10,
		ModeCounts:      modeMap,
		Peers:           detectPeers(dev),
		FirstSeen:       dev.firstSeen,
		LastSeen:        dev.lastSeen,
	}
}

// detectPeers detects whether a bidirectional link has two distinct RSSI clusters
// (e.g. a remote camera around -74 dBm and a nearby receiver/monitor around -43 dBm).
func detectPeers(dev *deviceState) []PeerCluster {
	if int(dev.maxRSSI)-int(dev.minRSSI) < 14 {
		return nil
	}
	const splitRSSI = -58 // dBm midpoint between near-field (~ -43 dBm) and remote (~ -74 dBm)
	var weakCnt, strongCnt uint64
	var weakSum, strongSum int64
	weakMin, weakMax := int8(0), int8(-127)
	strongMin, strongMax := int8(0), int8(-127)

	for negRssi, cnt := range dev.rssiHist {
		if cnt == 0 {
			continue
		}
		r := int8(-negRssi)
		if r < splitRSSI {
			weakCnt += cnt
			weakSum += int64(r) * int64(cnt)
			if weakMin == 0 || r < weakMin {
				weakMin = r
			}
			if r > weakMax {
				weakMax = r
			}
		} else {
			strongCnt += cnt
			strongSum += int64(r) * int64(cnt)
			if strongMin == 0 || r < strongMin {
				strongMin = r
			}
			if r > strongMax {
				strongMax = r
			}
		}
	}

	if weakCnt < 5 || strongCnt < 5 {
		return nil
	}
	weakAvg := float64(weakSum) / float64(weakCnt)
	strongAvg := float64(strongSum) / float64(strongCnt)
	if strongAvg-weakAvg < 12 {
		return nil
	}

	return []PeerCluster{
		{
			Label:       "Peer A (Remote / TX)",
			PacketCount: weakCnt,
			AvgRSSI:     math.Round(weakAvg*10) / 10,
			MinRSSI:     weakMin,
			MaxRSSI:     weakMax,
			DirTypes:    sortedKeys(dev.weakDirTypes),
		},
		{
			Label:       "Peer B (Near / RX)",
			PacketCount: strongCnt,
			AvgRSSI:     math.Round(strongAvg*10) / 10,
			MinRSSI:     strongMin,
			MaxRSSI:     strongMax,
			DirTypes:    sortedKeys(dev.strongDirTypes),
		},
	}
}

func sortedKeys(m map[string]struct{}) []string {
	if len(m) == 0 {
		return nil
	}
	out := make([]string, 0, len(m))
	for k := range m {
		out = append(out, k)
	}
	sort.Strings(out)
	return out
}
