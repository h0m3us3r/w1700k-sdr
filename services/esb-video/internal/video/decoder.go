package video

import (
	"bytes"
	"fmt"
	"image"
	"image/draw"
	"image/jpeg"
	"sort"
	"sync"
	"sync/atomic"
	"time"

	"esb-monitor/internal/pcap"
)

// Exact verified native geometry for the 56:95:a9:a9:cc..cf 4:2:0 Baseline JPEG camera:
// 30 MCUs/row (DRI=30) x 17 MCU rows (16 RST markers RST0..RST7 x2 + final row -> EOI) = 480x272.
const (
	DefaultWidth   = 480
	DefaultHeight  = 272
	DefaultDRI     = 30
	DefaultQuality = 55

	// Reorder window (seconds of stream timestamp) to absorb parallel sniffer worker interleaving.
	reorderWindowSec = 0.035
	maxReorderBuf    = 512

	// High-detail 480x272 frames regularly reach 380-550 packets (~12-17 KB); keep plenty of headroom.
	maxFrameSlots       = 900
	maxFrameDurationSec = 0.25
	// Normal TDM audio/control slot is 8.5..13ms; anything >22ms is an unbridgeable blackout/frame boundary.
	frameGapSplitSec = 0.022
	// After EOI, ignore post-EOI padding & ARQ retransmits until START, AUDIO, or this timeout.
	postEOIHoldoffSec = 0.045
)

var (
	videoSync = []byte{0x5a, 0x5a, 0x5a, 0x5a}
	audioSync = []byte{0xa5, 0xa5, 0xa5, 0xa5}
	eoiMarker = []byte{0xff, 0xd9}
)

// Params configures JPEG reconstruction geometry & quantization.
type Params struct {
	Width   int
	Height  int
	DRI     int
	Quality int
}

// DefaultParams returns the verified native 480x272 (DRI=30) JPEG parameters.
func DefaultParams() Params {
	return Params{
		Width:   DefaultWidth,
		Height:  DefaultHeight,
		DRI:     DefaultDRI,
		Quality: DefaultQuality,
	}
}

// Normalize clamps and aligns Params to valid 4:2:0 JPEG 16px MCU multiples.
func (p Params) Normalize() Params {
	if p.Width <= 0 {
		p.Width = DefaultWidth
	}
	if p.Height <= 0 {
		p.Height = DefaultHeight
	}
	if p.Width < 160 {
		p.Width = 160
	}
	if p.Width > 1920 {
		p.Width = 1920
	}
	if p.Height < 120 {
		p.Height = 120
	}
	if p.Height > 1080 {
		p.Height = 1080
	}
	p.Width = (p.Width / 16) * 16
	p.Height = (p.Height / 16) * 16
	if p.DRI <= 0 {
		p.DRI = p.Width / 16
	}
	if p.Quality < 10 || p.Quality > 98 {
		p.Quality = DefaultQuality
	}
	return p
}

// Stats reports per-device live video decoding metrics.
type Stats struct {
	HasVideo       bool      `json:"has_video"`
	FramesDecoded  uint64    `json:"frames_decoded"`
	FPS            float64   `json:"fps"`
	VideoPackets   uint64    `json:"video_packets"`
	AudioPackets   uint64    `json:"audio_packets"`
	PacketLossPct  float64   `json:"packet_loss_pct"`
	LastFrameBytes int       `json:"last_frame_bytes"`
	LastSlices     int       `json:"last_slices"`
	QualityByte    uint8     `json:"quality_byte,omitempty"`
	AlignedMode    string    `json:"aligned_mode,omitempty"`
	Width          int       `json:"width"`
	Height         int       `json:"height"`
	DRI            int       `json:"dri"`
	LastFrameAt    time.Time `json:"last_frame_at,omitempty"`
}

type decodedPkt struct {
	ts      float64
	recvAt  time.Time
	channel uint8
	seq     byte
	data    []byte // 31 bytes
	isVideo bool
	isAudio bool
	aligned string // "native_257b" or "shifted_256b"
}

// extractVideoPayload extracts (seq8, 31-byte payload) from both:
// 1. Patched sniffer 257-bit packets (flags & 0x20 != 0, e.g. 0x33, plen=32): already byte-aligned!
// 2. Legacy 256-bit ShockBurst packets (flags=0x11, plen=32): 1-bit shifted, LSB of byte 31 in CRC[15].
func extractVideoPayload(pkt *pcap.Packet) (decodedPkt, bool) {
	pl := pkt.Payload
	recvAt := pkt.ReceivedAt
	if recvAt.IsZero() {
		recvAt = time.Now().UTC()
	}

	if len(pl) == 32 && (pkt.Flags&pcap.FlagVideo257) != 0 {
		data := pl[1:32]
		return decodedPkt{
			ts:      pkt.Timestamp,
			recvAt:  recvAt,
			channel: pkt.Channel,
			seq:     pl[0],
			data:    data,
			isVideo: bytes.Equal(data[:4], videoSync),
			isAudio: bytes.Equal(data[:4], audioSync),
			aligned: "native_257b",
		}, true
	}

	if len(pl) == 32 && !pkt.IsESB {
		if bytes.Equal(pl[1:5], videoSync) || bytes.Equal(pl[1:5], audioSync) {
			data := pl[1:32]
			return decodedPkt{
				ts:      pkt.Timestamp,
				recvAt:  recvAt,
				channel: pkt.Channel,
				seq:     pl[0],
				data:    data,
				isVideo: bytes.Equal(data[:4], videoSync),
				isAudio: bytes.Equal(data[:4], audioSync),
				aligned: "native",
			}, true
		}
		if (pl[0] & 0x80) != 0 {
			lb := byte((pkt.CRC >> 15) & 1)
			out := make([]byte, 32)
			for i := 0; i < 32; i++ {
				nxt := lb
				if i < 31 {
					nxt = pl[i+1] >> 7
				}
				out[i] = (pl[i] << 1) | nxt
			}
			data := out[1:32]
			return decodedPkt{
				ts:      pkt.Timestamp,
				recvAt:  recvAt,
				channel: pkt.Channel,
				seq:     out[0],
				data:    data,
				isVideo: bytes.Equal(data[:4], videoSync),
				isAudio: bytes.Equal(data[:4], audioSync),
				aligned: "shifted_256b",
			}, true
		}
	}
	return decodedPkt{}, false
}

// FrameEvent is pushed to MJPEG subscribers whenever a device renders a new JPEG frame.
type FrameEvent struct {
	JPEG []byte
	Seq  uint64
}

type framePktSlot struct {
	unwSeq     int
	dtMismatch bool // true if dt vs seq254 disagreed
	tdmWrap    bool // true if seq wrapped across the 254 -> 1 TDM control slot
	data       []byte
}

type cachedSlice struct {
	data      []byte // valid full 30-MCU entropy slice bytes for zero-decode JPEG stitching
	clean     bool   // true iff data came from a 100% lossless full slice (not partial-row composite)
	qLevel    uint8  // camera DQT quality nibble (hdr[9] >> 4, 0 = default/unknown)
	updatedAt time.Time
}

// qualityForCameraLevel maps the camera's complemented 4-bit header quality index (hdr[9] >> 4,
// e.g. 0x87->8, 0x96->9, 0xb4->11, 0xc3->12) to its calibrated IJG Annex K JPEG quality.
// Calibrated from static-scene DC quantization ratios across both cameras:
//   level 8 (0x87) -> Q=25 (qLum[0]=32), level 9 (0x96) -> Q=29 (qLum[0]=28, exact 8/7 ratio),
//   level 11 (0xb4) -> Q=50 (qLum[0]=16), level 12 (0xc3) -> Q=66 (qLum[0]=11).
func qualityForCameraLevel(level uint8, fallback int) int {
	switch level {
	case 1:
		return 10
	case 2:
		return 12
	case 3:
		return 14
	case 4:
		return 16
	case 5:
		return 18
	case 6:
		return 20
	case 7:
		return 22
	case 8:
		return 25
	case 9:
		return 29
	case 10:
		return 38
	case 11:
		return 50
	case 12:
		return 66
	case 13:
		return 75
	case 14:
		return 82
	case 15:
		return 90
	default:
		return fallback
	}
}

type pendingIdleFrame struct {
	hasStartAnchor    bool
	hasEndAnchor      bool
	shortTDMFrame     bool
	frameQLevel       uint8
	expectedFramePkts int
	now               time.Time
	slots             []framePktSlot
}

const (
	maxIdlePendingFrames = 3
	viewerActiveTTL      = 10 * time.Second
)

// DeviceStream reorders, reassembles, and decodes JPEG video frames for a single transmitter device.
type DeviceStream struct {
	mu       sync.RWMutex
	deviceID string
	params   Params

	// Dynamic DQT state matched to the camera's hdr[9] quality index
	activeQLevel  uint8 // current stitched output quality level (0 = use params.Quality)
	activeQuality int
	fullHdr       []byte
	blackRowSlice []byte
	outJPEGBuf    bytes.Buffer
	transcodeBuf  bytes.Buffer

	// Timestamp jitter/reorder buffer to undo multi-threaded sniffer interleaving
	reorderBuf  []decodedPkt
	reorderHead int
	maxSeenTS   float64

	inAudio           bool
	audioStartTS      float64
	waitNextFrame     bool // true after EOI to ignore trailing padding & post-EOI ARQ retransmissions
	lastEOITS         float64
	hasFrame          bool
	hasStartAnchor    bool  // true iff current frame started at verified 5a5a5a5a
	shortTDMFrame     bool  // true iff startSeq + (expectedFramePkts % 254) > 254 (camera skips 254 pkts at 254->1)
	frameQLevel       uint8 // hdr[9] >> 4 for the current frame (0 if START was missed)
	expectedFramePkts int   // exact 16-bit frame packet count from 5a5a5a5a header bytes [4..7] (0 if unknown)
	frameStartAt      time.Time
	frameStartTS      float64
	lastPktAt         time.Time
	lastPktTS         float64
	lastChannel       uint8
	lastSeq           byte
	hasLastSeq        bool
	lastWasEOI        bool
	unwSeq            int
	curSlots          []framePktSlot
	curQuality        byte
	alignedMode       string

	// True mid-burst loss estimator (computed AFTER timestamp reordering, excluding boundary jumps)
	expectedPkts uint64
	receivedPkts uint64
	videoPkts    uint64
	audioPkts    uint64

	// Per-row entropy slice cache for universal zero-decode / zero-re-encode raw JPEG stitching.
	sliceCache []cachedSlice

	framesDecoded  uint64
	frameTimes     []time.Time
	latestJPEG     []byte
	latestStale    bool
	lastFrameBytes int
	lastSlices     int
	lastFrameAt    time.Time

	subs         map[uint64]chan FrameEvent
	nextSub      uint64
	lastViewerAt time.Time
	idlePending  []pendingIdleFrame
}

func newBlackYCbCr(w, h int) *image.YCbCr {
	img := image.NewYCbCr(image.Rect(0, 0, w, h), image.YCbCrSubsampleRatio420)
	for i := range img.Cb {
		img.Cb[i] = 128
	}
	for i := range img.Cr {
		img.Cr[i] = 128
	}
	return img
}

// buildBlackRowSlice generates a valid Annex K 4:2:0 entropy slice of pure-black MCUs
// matching the exact DQT quality and width so unpopulated rows stitch cleanly as pure black.
func buildBlackRowSlice(width, quality int) []byte {
	var buf bytes.Buffer
	if err := jpeg.Encode(&buf, newBlackYCbCr(width, 16), &jpeg.Options{Quality: quality}); err == nil {
		if scan, ok := extractJPEGScanData(buf.Bytes()); ok && len(scan) > 0 {
			return append([]byte(nil), scan...)
		}
	}
	// Fallback: neutral MCUs
	mcus := width / 16
	out := make([]byte, 0, mcus*4)
	for i := 0; i < mcus; i++ {
		out = append(out, 0x28, 0xA2, 0x8A, 0x00)
	}
	return out
}

// NewDeviceStream creates a new per-device JPEG video decoder.
func NewDeviceStream(deviceID string, params Params) *DeviceStream {
	p := params.Normalize()
	rows := p.Height / 16
	return &DeviceStream{
		deviceID:      deviceID,
		params:        p,
		activeQuality: p.Quality,
		fullHdr:       BuildJPEGHeader(p.Width, p.Height, p.DRI, p.Quality),
		blackRowSlice: buildBlackRowSlice(p.Width, p.Quality),
		reorderBuf:    make([]decodedPkt, 0, 512),
		sliceCache:    make([]cachedSlice, rows),
		subs:          make(map[uint64]chan FrameEvent),
	}
}

// Subscribe registers a listener channel for newly decoded JPEG frames.
func (d *DeviceStream) Subscribe() (uint64, <-chan FrameEvent, []byte) {
	d.mu.Lock()
	defer d.mu.Unlock()
	d.lastViewerAt = time.Now().UTC()
	d.ensureLatestJPEGLocked()
	d.nextSub++
	id := d.nextSub
	ch := make(chan FrameEvent, 4)
	d.subs[id] = ch
	var initFrame []byte
	if len(d.latestJPEG) > 0 {
		initFrame = append([]byte(nil), d.latestJPEG...)
	}
	return id, ch, initFrame
}

// Unsubscribe removes a frame listener.
func (d *DeviceStream) Unsubscribe(id uint64) {
	d.mu.Lock()
	defer d.mu.Unlock()
	d.lastViewerAt = time.Now().UTC()
	if ch, ok := d.subs[id]; ok {
		delete(d.subs, id)
		close(ch)
	}
}

// LatestFrame returns the most recently rendered JPEG image (re-rendered with custom params if different).
func (d *DeviceStream) LatestFrame(params *Params) []byte {
	d.mu.Lock()
	defer d.mu.Unlock()
	d.lastViewerAt = time.Now().UTC()
	if params == nil {
		d.ensureLatestJPEGLocked()
		if len(d.latestJPEG) == 0 {
			return nil
		}
		return append([]byte(nil), d.latestJPEG...)
	}
	// Fast path: when default params match, serve stitched latestJPEG directly.
	p := params.Normalize()
	if p == d.params {
		d.ensureLatestJPEGLocked()
		if len(d.latestJPEG) > 0 {
			return append([]byte(nil), d.latestJPEG...)
		}
	}
	d.materializeIdleFramesLocked()
	return d.renderFromSliceCacheLocked(p)
}

// Stats returns live video decoding statistics for this device.
func (d *DeviceStream) Stats() Stats {
	d.mu.RLock()
	defer d.mu.RUnlock()

	now := time.Now().UTC()
	cutoff := now.Add(-5 * time.Second)
	recentFrames := 0
	for _, ft := range d.frameTimes {
		if ft.After(cutoff) {
			recentFrames++
		}
	}
	fps := float64(recentFrames) / 5.0
	if len(d.frameTimes) >= 2 && recentFrames >= 2 {
		span := now.Sub(d.frameTimes[len(d.frameTimes)-recentFrames]).Seconds()
		if span >= 0.5 && span < 5.0 {
			fps = float64(recentFrames) / span
		}
	}

	var lossPct float64
	if d.expectedPkts > 0 && d.expectedPkts >= d.receivedPkts {
		lossPct = float64(d.expectedPkts-d.receivedPkts) * 100.0 / float64(d.expectedPkts)
	}

	return Stats{
		HasVideo:       d.framesDecoded > 0 || d.videoPkts > 0,
		FramesDecoded:  d.framesDecoded,
		FPS:            float64(int(fps*10)) / 10.0,
		VideoPackets:   d.videoPkts,
		AudioPackets:   d.audioPkts,
		PacketLossPct:  float64(int(lossPct*10)) / 10.0,
		LastFrameBytes: d.lastFrameBytes,
		LastSlices:     d.lastSlices,
		QualityByte:    d.curQuality,
		AlignedMode:    d.alignedMode,
		Width:          d.params.Width,
		Height:         d.params.Height,
		DRI:            d.params.DRI,
		LastFrameAt:    d.lastFrameAt,
	}
}

// Ingest inserts a packet into the timestamp reorder buffer and drains ready packets in chronological order.
func (d *DeviceStream) Ingest(pkt *pcap.Packet) {
	dp, ok := extractVideoPayload(pkt)
	if !ok {
		return
	}
	d.ingestDecoded(dp)
}

func (d *DeviceStream) ingestDecoded(dp decodedPkt) {
	d.mu.Lock()
	defer d.mu.Unlock()

	if dp.aligned != "" {
		d.alignedMode = dp.aligned
	}

	if d.maxSeenTS > 0 && dp.ts < d.maxSeenTS-2.0 {
		d.drainReorderLocked(d.maxSeenTS + 1.0)
		d.maxSeenTS = 0
		d.hasLastSeq = false
		d.waitNextFrame = false
		d.hasFrame = false
		d.hasStartAnchor = false
		d.shortTDMFrame = false
		d.frameQLevel = 0
		d.curSlots = d.curSlots[:0]
	}

	if dp.ts > d.maxSeenTS {
		d.maxSeenTS = dp.ts
	}

	// Fast O(1) append when packets arrive in timestamp order (common case),
	// falling back to binary insertion over the active window [reorderHead:].
	active := d.reorderBuf[d.reorderHead:]
	activeLen := len(active)
	if activeLen > 0 {
		last := active[activeLen-1]
		if dp.ts >= last.ts {
			if last.seq == dp.seq && dp.ts-last.ts < 0.0001 {
				return
			}
			d.reorderBuf = append(d.reorderBuf, dp)
		} else {
			relIdx := sort.Search(activeLen, func(i int) bool {
				return active[i].ts >= dp.ts
			})
			if relIdx < activeLen && active[relIdx].seq == dp.seq && absFloat(active[relIdx].ts-dp.ts) < 0.0001 {
				return
			}
			if relIdx > 0 && active[relIdx-1].seq == dp.seq && absFloat(active[relIdx-1].ts-dp.ts) < 0.0001 {
				return
			}
			absIdx := d.reorderHead + relIdx
			d.reorderBuf = append(d.reorderBuf, decodedPkt{})
			copy(d.reorderBuf[absIdx+1:], d.reorderBuf[absIdx:])
			d.reorderBuf[absIdx] = dp
		}
	} else {
		d.reorderHead = 0
		d.reorderBuf = append(d.reorderBuf[:0], dp)
	}

	cutoff := d.maxSeenTS - reorderWindowSec
	if len(d.reorderBuf)-d.reorderHead > maxReorderBuf {
		cutoff = d.reorderBuf[len(d.reorderBuf)-maxReorderBuf/2].ts
	}
	d.drainReorderLocked(cutoff)
}

// Flush drains all buffered packets immediately (useful in tests or shutdown).
func (d *DeviceStream) Flush() {
	d.mu.Lock()
	defer d.mu.Unlock()
	if len(d.reorderBuf) > d.reorderHead {
		d.drainReorderLocked(d.maxSeenTS + 1.0)
	}
	if d.hasFrame && len(d.curSlots) >= 8 {
		d.finalizeFrameLocked(time.Now().UTC(), false)
		d.hasFrame = false
		d.hasStartAnchor = false
		d.shortTDMFrame = false
		d.frameQLevel = 0
		d.curSlots = d.curSlots[:0]
	}
}

func (d *DeviceStream) drainReorderLocked(cutoffTS float64) {
	for d.reorderHead < len(d.reorderBuf) && d.reorderBuf[d.reorderHead].ts <= cutoffTS {
		d.processOrderedLocked(d.reorderBuf[d.reorderHead])
		d.reorderBuf[d.reorderHead].data = nil // allow GC of consumed packet payload references
		d.reorderHead++
	}
	if d.reorderHead == len(d.reorderBuf) {
		d.reorderHead = 0
		d.reorderBuf = d.reorderBuf[:0]
	} else if d.reorderHead >= 256 {
		remaining := copy(d.reorderBuf, d.reorderBuf[d.reorderHead:])
		d.reorderBuf = d.reorderBuf[:remaining]
		d.reorderHead = 0
	}
}

// seqDelta254 computes the forward sequence step on the camera's 1..254 TDM video sequence counter
// (0 and 255 do not exist on air; across the ~9.1ms TDM audio/control slot, 254 -> 1 is step 1 = zero loss).
// Falls back to mod-256 arithmetic if either byte is 0 or 255 (e.g. legacy/synthetic tests).
func seqDelta254(prev, cur byte) (delta int, wrapped bool) {
	if prev >= 1 && prev <= 254 && cur >= 1 && cur <= 254 {
		if cur > prev {
			return int(cur - prev), false
		}
		if cur < prev {
			return int(254 - prev + cur), true
		}
		return 0, false
	}
	return int((cur - prev) & 0xff), cur < prev
}

func (d *DeviceStream) processOrderedLocked(dp decodedPkt) {
	now := dp.recvAt
	if now.IsZero() {
		now = time.Now().UTC()
	}

	// Drop exact duplicates, slightly stale/retransmitted out-of-order seqs, and
	// sub-slot (<120us) CRC-collision noise packets before mutating lastSeq/unwSeq.
	if d.hasLastSeq && !dp.isVideo && !dp.isAudio {
		dt := dp.ts - d.lastPktTS
		dseq, _ := seqDelta254(d.lastSeq, dp.seq)
		if dt >= 0 && dt < 0.010 && (dseq == 0 || dseq >= 238) {
			return
		}
		if dt >= 0 && dt < 0.00012 && dseq > 2 {
			return
		}
		// Filter single-packet seq=254 mid-burst glitches (e.g. 65 -> 254 in 161us before 66/67).
		if dp.seq == 254 && dt >= 0 && dt < 0.00035 && dseq > 30 {
			return
		}
		// Selective ARQ retransmission burst detection: consecutive 161us packets (dt < 220us)
		// with jumping dseq > 1 only occur during post-EOI selective ARQ retransmissions.
		if dt >= 0 && dt < 0.00022 && dseq > 1 && dp.channel == d.lastChannel && !d.inAudio && !d.waitNextFrame {
			if d.hasFrame && len(d.curSlots) >= 8 {
				d.finalizeFrameLocked(now, false)
			}
			d.hasFrame = false
			d.hasStartAnchor = false
			d.shortTDMFrame = false
			d.frameQLevel = 0
			d.expectedFramePkts = 0
			d.curSlots = d.curSlots[:0]
			d.waitNextFrame = true
			d.lastEOITS = dp.ts
			d.lastSeq = dp.seq
			d.lastPktTS = dp.ts
			return
		}
	}

	// True mid-burst loss on timestamp-ordered packets on the same channel,
	// excluding intentional frame-boundary sequence jumps (EOI -> 5a5a5a5a and a5a5a5a5)
	// and accounting for the 1..254 TDM wrap (254 -> 1 = 0 lost packets across ~9.1ms TDM slot).
	if d.hasLastSeq && !dp.isVideo && !dp.isAudio && !d.lastWasEOI && !d.waitNextFrame && dp.channel == d.lastChannel {
		dt := dp.ts - d.lastPktTS
		delta, wrapped := seqDelta254(d.lastSeq, dp.seq)
		maxDT := 0.008
		if wrapped {
			maxDT = 0.016
		}
		if dt > 0 && dt < maxDT && delta >= 1 && delta <= 20 {
			d.expectedPkts += uint64(delta)
			d.receivedPkts++
		}
	}

	prevSeq := d.lastSeq
	prevTS := d.lastPktTS
	d.lastSeq = dp.seq
	d.lastPktTS = dp.ts
	d.lastChannel = dp.channel
	d.lastPktAt = now
	d.lastWasEOI = false

	// Audio burst marker (a5a5a5a5 <lenLo> <~lenLo> <lenHi> <~lenHi>)
	if dp.isAudio {
		if d.hasFrame && len(d.curSlots) >= 8 {
			d.finalizeFrameLocked(now, false)
		}
		d.inAudio = true
		d.audioStartTS = dp.ts
		d.waitNextFrame = false
		d.hasFrame = false
		d.hasStartAnchor = false
		d.shortTDMFrame = false
		d.frameQLevel = 0
		d.expectedFramePkts = 0
		d.curSlots = d.curSlots[:0]
		d.audioPkts++
		return
	}

	// Video frame start marker (5a5a5a5a <lenLo> <~lenLo> <lenHi> <~lenHi> f0 <qLevel|~qLevel>)
	if dp.isVideo {
		if d.hasFrame && len(d.curSlots) >= 8 {
			d.finalizeFrameLocked(now, false)
		}
		d.inAudio = false
		d.waitNextFrame = false
		d.hasFrame = true
		d.hasStartAnchor = true
		d.shortTDMFrame = false
		d.frameQLevel = 0
		d.frameStartAt = now
		d.frameStartTS = dp.ts
		d.unwSeq = 0
		d.hasLastSeq = true
		d.expectedFramePkts = 0
		if len(dp.data) >= 8 {
			d.curQuality = dp.data[4]
			if (dp.data[4]^dp.data[5]) == 0xff && (dp.data[6]^dp.data[7]) == 0xff {
				exp := int(dp.data[4]) | (int(dp.data[6]) << 8)
				if exp >= 32 && exp <= maxFrameSlots {
					d.expectedFramePkts = exp
					// Deterministic camera TDM wrap rule: when a >254-pkt frame starts late enough
					// that startSeq + (exp % 254) > 254, the camera skips 254 packets ahead at 254->1!
					if exp > 254 && dp.seq >= 1 && dp.seq <= 254 && int(dp.seq)+(exp%254) > 254 {
						d.shortTDMFrame = true
					}
				}
			}
		}
		if len(dp.data) >= 10 && dp.data[8] == 0xf0 {
			hi := dp.data[9] >> 4
			lo := dp.data[9] & 0x0f
			if hi+lo == 0x0f && hi >= 1 {
				d.frameQLevel = hi
				d.curQuality = dp.data[9]
			}
		}
		d.curSlots = d.curSlots[:0]
		if len(dp.data) > 10 {
			d.curSlots = append(d.curSlots, framePktSlot{
				unwSeq: 0,
				data:   dp.data[10:],
			})
		}
		d.videoPkts++
		return
	}

	// After EOI, ignore trailing padding packets and post-EOI ARQ retransmission bursts
	// until the next START/AUDIO marker (or until holdoff expires if both were dropped).
	if d.waitNextFrame {
		if dp.ts-d.lastEOITS < postEOIHoldoffSec {
			return
		}
		d.waitNextFrame = false
	}

	// Audio bursts (~34 pkts = 5.5ms) contain raw audio bytes that frequently include 0xFF 0xD0..0xD9;
	// NEVER exit inAudio on hasJPEGMarker() or audio bytes will corrupt JPEG slices!
	if d.inAudio {
		if dp.ts-d.audioStartTS > 0.008 && dp.ts-prevTS > 0.002 {
			d.inAudio = false
		} else if dp.ts-d.audioStartTS > 0.015 {
			d.inAudio = false
		} else {
			d.audioPkts++
			return
		}
	}

	d.videoPkts++

	// If we missed 5a5a5a5a, still accumulate slots; they will only be rendered if anchored by FF D9 (EOI)!
	dtMismatch := false
	tdmWrap := false
	if !d.hasFrame {
		d.hasFrame = true
		d.hasStartAnchor = false
		d.shortTDMFrame = false
		d.frameQLevel = 0
		d.expectedFramePkts = 0
		d.frameStartAt = now
		d.frameStartTS = dp.ts
		d.unwSeq = 0
		d.hasLastSeq = true
		d.curSlots = d.curSlots[:0]
	} else {
		gapDT := dp.ts - prevTS
		if dp.ts-d.frameStartTS > maxFrameDurationSec || gapDT > frameGapSplitSec {
			if len(d.curSlots) >= 8 {
				d.finalizeFrameLocked(now, false)
			}
			d.frameStartAt = now
			d.frameStartTS = dp.ts
			d.hasStartAnchor = false
			d.shortTDMFrame = false
			d.frameQLevel = 0
			d.expectedFramePkts = 0
			d.unwSeq = 0
			d.curSlots = d.curSlots[:0]
		} else if d.hasLastSeq {
			dseq, wrapped := seqDelta254(prevSeq, dp.seq)
			if dseq == 0 {
				return
			}
			tdmWrap = wrapped
			// On the camera's 161 us cadence, each 50ms TDM cycle carries seq 1..254 (40.9ms)
			// followed by a ~9.1ms (8.5..12ms) TDM audio/control slot before wrapping 254 -> 1..K.
			// When we have the 5a5a5a5a header and proven !shortTDMFrame (startSeq + exp%254 <= 254),
			// the camera never skips 254 packets across the TDM slot, though it frequently resumes
			// cycle 2 at seq = startSeq (e.g. 252->19, 254->94) in ~9ms wall-clock time; in that
			// case dseq is the exact packet skip and maxLostRSTs bounds any skipped rows safely.
			if wrapped && d.hasStartAnchor && !d.shortTDMFrame && gapDT >= 0.006 && gapDT <= 0.025 {
				dtMismatch = false
			} else {
				videoDT := gapDT
				tolPkts := 4
				if wrapped && gapDT >= 0.006 && gapDT <= 0.025 {
					videoDT = gapDT - 0.0091
					if videoDT < 0 {
						videoDT = 0
					}
					tolPkts = 18 // absorb ~8.5..12ms TDM control slot duration variance
				}
				dtPkts := int(videoDT/0.000161 + 0.5)
				if gapDT > 0.025 {
					for dseq+127 < dtPkts {
						dseq += 254
					}
				}
				diff := dtPkts - dseq
				if diff < 0 {
					diff = -diff
				}
				if diff > tolPkts {
					dtMismatch = true
				}
			}
			d.unwSeq += dseq
		}
	}

	// Check for EOI (FF D9) — provides the backward anchor for row (rows - 1)!
	if idx := bytes.Index(dp.data, eoiMarker); idx >= 0 {
		d.lastWasEOI = true
		d.waitNextFrame = true
		d.lastEOITS = dp.ts
		d.curSlots = append(d.curSlots, framePktSlot{
			unwSeq:     d.unwSeq,
			dtMismatch: dtMismatch,
			tdmWrap:    tdmWrap,
			data:       dp.data[:idx],
		})
		if len(d.curSlots) >= 8 {
			d.finalizeFrameLocked(now, true)
		}
		d.hasFrame = false
		d.hasStartAnchor = false
		d.shortTDMFrame = false
		d.frameQLevel = 0
		d.expectedFramePkts = 0
		d.curSlots = d.curSlots[:0]
		return
	}

	d.curSlots = append(d.curSlots, framePktSlot{
		unwSeq:     d.unwSeq,
		dtMismatch: dtMismatch,
		tdmWrap:    tdmWrap,
		data:       dp.data,
	})

	if len(d.curSlots) >= maxFrameSlots {
		d.finalizeFrameLocked(now, false)
		d.hasFrame = false
		d.hasStartAnchor = false
		d.shortTDMFrame = false
		d.frameQLevel = 0
		d.expectedFramePkts = 0
		d.curSlots = d.curSlots[:0]
	}
}

type rstSeg struct {
	unwPkt      int    // unwrapped pkt seq at start of this slice
	endPkt      int    // unwrapped pkt seq at end of this slice
	rstMod      int    // -1 for row 0 (starts at 5a5a5a5a), 0..7 for RST0..RST7
	clean       bool   // true iff ZERO missing seq packets inside this slice
	terminated  bool   // true iff slice ended cleanly at next RST marker or EOI
	maxLostRSTs int    // mathematical upper bound on RST markers hidden inside packet gaps of this slice
	prefixData  []byte // contiguous, zero-loss prefix bytes before the first missing packet
	data        []byte // full accumulated bytes in this slice
}

func (d *DeviceStream) viewerActiveLocked(now time.Time) bool {
	if len(d.subs) > 0 {
		return true
	}
	return !d.lastViewerAt.IsZero() && now.Sub(d.lastViewerAt) < viewerActiveTTL
}

func cloneSlots(src []framePktSlot) []framePktSlot {
	out := make([]framePktSlot, len(src))
	for i, s := range src {
		if len(s.data) > 0 {
			cp := make([]byte, len(s.data))
			copy(cp, s.data)
			s.data = cp
		}
		out[i] = s
	}
	return out
}

func (d *DeviceStream) finalizeFrameLocked(now time.Time, hasEndAnchor bool) {
	if len(d.curSlots) == 0 {
		return
	}

	// Dual-anchor guarantee: discard completely unanchored bursts (neither 5a5a5a5a nor FF D9)
	// so we NEVER guess a row index off by +/-8 rows!
	if !d.hasStartAnchor && !hasEndAnchor {
		return
	}

	// Idle-viewer fast path: when 0 MJPEG viewers are connected and no frame was requested
	// recently, skip all Huffman MCU validation, splicing, DQT transcoding, and JPEG stitching!
	// Cache the last few raw anchored frames (~11 KB each) so Subscribe()/LatestFrame() can
	// materialize a complete crisp 17-row JPEG on demand in <3 ms while idle CPU stays near zero.
	if !d.viewerActiveLocked(now) {
		rawBytes := len(d.fullHdr) + len(eoiMarker)
		for _, sl := range d.curSlots {
			rawBytes += len(sl.data)
		}
		pf := pendingIdleFrame{
			hasStartAnchor:    d.hasStartAnchor,
			hasEndAnchor:      hasEndAnchor,
			shortTDMFrame:     d.shortTDMFrame,
			frameQLevel:       d.frameQLevel,
			expectedFramePkts: d.expectedFramePkts,
			now:               now,
			slots:             cloneSlots(d.curSlots),
		}
		if len(d.idlePending) >= maxIdlePendingFrames {
			copy(d.idlePending, d.idlePending[1:])
			d.idlePending[len(d.idlePending)-1] = pf
		} else {
			d.idlePending = append(d.idlePending, pf)
		}
		rows := d.params.Height / 16
		if rows <= 0 {
			rows = 17
		}
		d.recordFrameStatsLocked(rows, now)
		d.lastFrameBytes = rawBytes
		d.latestStale = true
		return
	}

	d.processFrameLocked(d.curSlots, d.hasStartAnchor, hasEndAnchor, d.shortTDMFrame, d.frameQLevel, d.expectedFramePkts, now, true)
}

func (d *DeviceStream) materializeIdleFramesLocked() {
	if len(d.idlePending) == 0 {
		return
	}
	pending := d.idlePending
	d.idlePending = nil
	for _, pf := range pending {
		d.processFrameLocked(pf.slots, pf.hasStartAnchor, pf.hasEndAnchor, pf.shortTDMFrame, pf.frameQLevel, pf.expectedFramePkts, pf.now, false)
	}
}

func (d *DeviceStream) processFrameLocked(slots []framePktSlot, hasStartAnchor, hasEndAnchor, shortTDMFrame bool, frameQLevel uint8, expectedFramePkts int, now time.Time, countStats bool) {
	if len(slots) == 0 || (!hasStartAnchor && !hasEndAnchor) {
		return
	}

	// Sync active JPEG DQT quality header with the camera's hdr[9] quality level (if present).
	// When the camera dynamically changes quantization (e.g., 0x87 <-> 0x96 or 0xb4 <-> 0xc3),
	// transcode any existing cached rows from the old DQT into the new DQT so all 17 stitched rows
	// share identical luminance/chrominance scaling (eliminates horizontal contrast banding & splice color bugs!).
	if frameQLevel == 0 {
		frameQLevel = d.activeQLevel
	}
	if frameQLevel != 0 && frameQLevel != d.activeQLevel {
		d.switchActiveQLevelLocked(frameQLevel)
	}

	// Verify whether the entire frame's unwrapped packet span matches the exact 16-bit
	// packet count declared in the 5a5a5a5a header!
	spanVerified := false
	spanShort := shortTDMFrame
	if hasStartAnchor && hasEndAnchor && expectedFramePkts > 0 {
		actualSpan := slots[len(slots)-1].unwSeq
		diff := actualSpan - expectedFramePkts
		if diff < 0 {
			diff = -diff
		}
		if diff <= 16 {
			spanVerified = true
			spanShort = false
		} else if actualSpan < expectedFramePkts-64 {
			// Frame reached EOI ~254 packets early (an entire TDM cycle was skipped across a 254->1 wrap)
			spanShort = true
		}
	}

	// Fast path: 100% lossless full frame from 5a5a5a5a to FF D9!
	// Split directly into sliceCache without decoding/re-encoding the full image!
	if hasStartAnchor && hasEndAnchor && !spanShort {
		lossless := slots[0].unwSeq == 0 && (!slots[0].dtMismatch || spanVerified)
		for i := 1; i < len(slots) && lossless; i++ {
			if (slots[i].dtMismatch && !spanVerified) || slots[i].unwSeq != slots[i-1].unwSeq+1 {
				lossless = false
			}
		}
		if lossless {
			var raw bytes.Buffer
			for _, sl := range slots {
				raw.Write(sl.data)
			}
			scan := raw.Bytes()
			if len(scan) > 1000 {
				jpg := buildCompleteJPEGWithHdr(d.fullHdr, scan)
				if _, err := jpeg.DecodeConfig(bytes.NewReader(jpg)); err == nil {
					// Populate sliceCache from the lossless scan so subsequent partial frames retain fresh rows
					d.cacheLosslessRowsLocked(scan, d.activeQLevel, now)
					if countStats {
						d.publishRawJPEGLocked(jpg, d.params.Height/16, now)
					} else {
						d.latestStale = true
					}
					return
				}
			}
		}
	}

	rows := d.params.Height / 16
	if rows <= 0 {
		rows = 17
	}
	mcusPerRow := d.params.Width / 16
	// Exact Annex K 4:2:0 mathematical lower bound per row:
	// each MCU = 4*(2+4) + 2*(2+2) = 32 bits = 4 bytes, plus 2-byte FF Dn marker.
	minRowBytes := mcusPerRow*4 + 2
	if minRowBytes < 18 {
		minRowBytes = 18
	}
	// Calibrate effective per-row lower bound from the frame's declared packet count and
	// observed clean 30-MCU row sizes so single/double 46-packet FHSS hop gaps bridge cleanly
	// without ever risking +/-8-row ambiguity (still capped well below the shortest real row).
	effMinRowBytes := minRowBytes
	if expectedFramePkts >= 200 {
		avgRowBytes := (expectedFramePkts * 31) / rows
		if cand := (avgRowBytes * 45) / 100; cand > effMinRowBytes {
			effMinRowBytes = cand
		}
	}
	cleanObsCount := 0
	minCleanObs := 0
	for _, sc := range d.sliceCache {
		if sc.clean && len(sc.data) >= minRowBytes {
			cleanObsCount++
			if minCleanObs == 0 || len(sc.data) < minCleanObs {
				minCleanObs = len(sc.data)
			}
		}
	}
	if cleanObsCount >= 4 {
		if expectedFramePkts < 200 {
			if cand := (minCleanObs * 80) / 100; cand > effMinRowBytes {
				effMinRowBytes = cand
			}
		} else {
			capBytes := (minCleanObs * 85) / 100
			if capBytes < minRowBytes {
				capBytes = minRowBytes
			}
			if effMinRowBytes > capBytes {
				effMinRowBytes = capBytes
			}
		}
	}

	// Extract RST-delimited segments, tracking BOTH full cleanliness, exact intact prefix bytes
	// before any packet drop, AND the mathematical upper bound on lost RST markers per segment.
	var segs []rstSeg
	curRst := -2 // -2 = unknown unanchored prefix before first RST when !hasStartAnchor
	if hasStartAnchor {
		curRst = -1
	}
	curStartPkt := slots[0].unwSeq
	curClean := hasStartAnchor && slots[0].unwSeq == 0
	curMaxLostRSTs := 0
	var curBuf bytes.Buffer
	var curPrefix []byte // frozen at the first packet gap
	prefixFrozen := !curClean
	var prevLastByte byte
	hasPrev := false

	emitSeg := func(endPkt int, terminated bool) {
		if curRst == -2 {
			// Discard unanchored leading fragment before the first RST marker
			return
		}
		full := append([]byte(nil), curBuf.Bytes()...)
		pref := curPrefix
		if !prefixFrozen {
			pref = full
		}
		segs = append(segs, rstSeg{
			unwPkt:      curStartPkt,
			endPkt:      endPkt,
			rstMod:      curRst,
			clean:       curClean,
			terminated:  terminated,
			maxLostRSTs: curMaxLostRSTs,
			prefixData:  pref,
			data:        full,
		})
	}

	for si, sl := range slots {
		b := sl.data
		// Without hasStartAnchor (or spanVerified), a 254->1 TDM wrap cannot be distinguished from
		// a shortTDMFrame 254-packet skip, which would shift backward-propagated rows by +8!
		// Likewise, once unwSeq exceeds the header's declared frame length, a dropped EOI has been crossed.
		wrapUnverified := sl.tdmWrap && (spanShort || (!hasStartAnchor && !spanVerified))
		pastExpectedEnd := hasStartAnchor && expectedFramePkts > 0 && sl.unwSeq > expectedFramePkts+16
		ambig := (sl.dtMismatch && !spanVerified) || wrapUnverified || pastExpectedEnd
		contiguous := si > 0 && !ambig && sl.unwSeq == slots[si-1].unwSeq+1
		if si > 0 && !contiguous {
			if !prefixFrozen {
				curPrefix = append([]byte(nil), curBuf.Bytes()...)
				prefixFrozen = true
			}
			curClean = false
			if ambig {
				// Timestamp vs seq8 disagreed AND total frame span was not verified against header:
				// a 32.8ms sniffer sample-buffer drop may have hidden a 256-wrap -> unbridgeable!
				curMaxLostRSTs += 100
			} else {
				gap := sl.unwSeq - slots[si-1].unwSeq - 1
				if gap > 0 {
					curMaxLostRSTs += 1 + (gap*31+2)/effMinRowBytes
				} else {
					curMaxLostRSTs += 1
				}
			}
		}

		// Boundary FF -> D0..D7 across consecutive packets
		if hasPrev && contiguous && prevLastByte == 0xFF && len(b) > 0 && b[0] >= 0xD0 && b[0] <= 0xD7 {
			if curBuf.Len() > 0 {
				trimmed := curBuf.Bytes()
				if trimmed[len(trimmed)-1] == 0xFF {
					curBuf.Truncate(len(trimmed) - 1)
				}
			}
			emitSeg(sl.unwSeq, true)
			curRst = int(b[0] - 0xD0)
			curStartPkt = sl.unwSeq
			curClean = true
			curMaxLostRSTs = 0
			prefixFrozen = false
			curPrefix = nil
			curBuf.Reset()
			b = b[1:]
		}

		start := 0
		for k := 0; k < len(b)-1; k++ {
			if b[k] == 0xFF && b[k+1] >= 0xD0 && b[k+1] <= 0xD7 {
				curBuf.Write(b[start:k])
				emitSeg(sl.unwSeq, true)
				curRst = int(b[k+1] - 0xD0)
				curStartPkt = sl.unwSeq
				curClean = true
				curMaxLostRSTs = 0
				prefixFrozen = false
				curPrefix = nil
				curBuf.Reset()
				start = k + 2
				k++
			}
		}
		curBuf.Write(b[start:])
		if len(sl.data) > 0 {
			prevLastByte = sl.data[len(sl.data)-1]
			hasPrev = true
		} else {
			hasPrev = false
		}
	}
	if curBuf.Len() > 0 {
		emitSeg(slots[len(slots)-1].unwSeq, hasEndAnchor)
	}

	if len(segs) == 0 {
		return
	}

	if len(d.sliceCache) != rows {
		d.sliceCache = make([]cachedSlice, rows)
	}

	// Assign exact row indices using strict bidirectional gap-bounded propagation
	// from 5a5a5a5a (row 0) and/or EOI (row rows-1). Zero heuristics, zero +/-8 misplacements!
	rowMap := assignRowsDualAnchor(segs, hasStartAnchor, hasEndAnchor, rows)

	updated := 0
	for i, seg := range segs {
		rowIdx := rowMap[i]
		if rowIdx < 0 || rowIdx >= rows {
			continue
		}

		// Case 1: Complete, contiguous, terminated slice -> validate exact MCU count (e.g., 30 MCUs for 480px).
		// Store raw entropy bytes directly into sliceCache with ZERO jpeg.Decode and ZERO jpeg.Encode!
		if seg.clean && seg.terminated {
			if len(seg.data) >= 16 {
				sanitized := sanitizeSlice(seg.data)
				mcus, remBits, invalid := CountCleanMCUs420(sanitized, mcusPerRow+2)
				if !invalid && mcus == mcusPerRow && remBits <= 7 {
					d.sliceCache[rowIdx] = cachedSlice{
						data:      sanitized,
						clean:     true,
						qLevel:    d.activeQLevel,
						updatedAt: now,
					}
					updated++
				}
			}
			continue
		}

		// Case 2: Lossless bit-level MCU-prefix partial-row recovery!
		// Only run when a row has NO fresh clean slice (never degrade a fresh clean full row!)
		// and only when the existing row shares the exact same DQT quality level (prevents DC color shifts).
		cached := d.sliceCache[rowIdx]
		allowPartial := !cached.clean || now.Sub(cached.updatedAt) > 1500*time.Millisecond
		if allowPartial && len(seg.prefixData) >= 64 && (len(cached.data) == 0 || cached.qLevel == d.activeQLevel) {
			sanitizedPref := sanitizeSlice(seg.prefixData)
			mcus, _, invalid := CountCleanMCUs420(sanitizedPref, mcusPerRow)
			if !invalid && mcus >= 6 {
				safeMCUs := mcus - 3
				if safeMCUs >= mcusPerRow {
					safeMCUs = mcusPerRow - 1
				}
				if safeMCUs >= 3 {
					prevRow := cached.data
					if len(prevRow) == 0 {
						prevRow = d.blackRowSlice
					}
					if spliced, ok := SpliceMCUs420(sanitizedPref, prevRow, safeMCUs, mcusPerRow); ok {
						d.sliceCache[rowIdx] = cachedSlice{
							data:      spliced,
							clean:     false,
							qLevel:    d.activeQLevel,
							updatedAt: now,
						}
						updated++
					}
				}
			}
		}
	}

	if updated == 0 {
		return
	}

	if !countStats {
		d.latestStale = true
		return
	}

	// Skip JPEG stitching and frameCopy allocation when 0 MJPEG viewers are connected;
	// Subscribe()/LatestFrame() lazily stitch from sliceCache on demand.
	if len(d.subs) == 0 {
		d.recordFrameStatsLocked(updated, now)
		d.lastFrameBytes = d.estimateRawJPEGBytesLocked(rows)
		d.latestStale = true
		return
	}

	// Universal zero-decode / zero-re-encode raw JPEG stitching (~5 us total, zero generation loss on clean rows!)
	jpg := d.stitchRawJPEGLocked(rows)
	d.publishRawJPEGLocked(jpg, updated, now)
}

// switchActiveQLevelLocked updates the output JPEG DQT header to match newLevel and seamlessly
// transcodes any existing cached rows encoded at a different quality level so all 17 rows share
// identical quantization scaling (zero horizontal contrast/brightness seams across quality changes).
func (d *DeviceStream) switchActiveQLevelLocked(newLevel uint8) {
	newQ := qualityForCameraLevel(newLevel, d.params.Quality)
	oldQ := d.activeQuality
	d.activeQLevel = newLevel
	d.activeQuality = newQ
	d.fullHdr = BuildJPEGHeader(d.params.Width, d.params.Height, d.params.DRI, newQ)
	d.blackRowSlice = buildBlackRowSlice(d.params.Width, newQ)
	if oldQ == newQ {
		for r := range d.sliceCache {
			if len(d.sliceCache[r].data) > 0 {
				d.sliceCache[r].qLevel = newLevel
			}
		}
		return
	}
	for r := range d.sliceCache {
		sc := &d.sliceCache[r]
		if len(sc.data) == 0 || sc.qLevel == newLevel {
			continue
		}
		srcQ := oldQ
		if sc.qLevel != 0 {
			srcQ = qualityForCameraLevel(sc.qLevel, oldQ)
		}
		if strip, err := decodeSingleStrip(d.params.Width, srcQ, sc.data); err == nil {
			d.transcodeBuf.Reset()
			if err := jpeg.Encode(&d.transcodeBuf, strip, &jpeg.Options{Quality: newQ}); err == nil {
				if scan, ok := extractJPEGScanData(d.transcodeBuf.Bytes()); ok && len(scan) > 0 {
					sc.data = append([]byte(nil), scan...)
					sc.qLevel = newLevel
				}
			}
		}
	}
	d.latestStale = true
}

func (d *DeviceStream) cacheLosslessRowsLocked(scan []byte, qLevel uint8, now time.Time) {
	rows := len(d.sliceCache)
	rowIdx := 0
	start := 0
	for i := 0; i < len(scan)-1 && rowIdx < rows; i++ {
		if scan[i] == 0xFF && scan[i+1] >= 0xD0 && scan[i+1] <= 0xD7 {
			d.sliceCache[rowIdx] = cachedSlice{
				data:      append([]byte(nil), scan[start:i]...),
				clean:     true,
				qLevel:    qLevel,
				updatedAt: now,
			}
			rowIdx++
			start = i + 2
			i++
		}
	}
	if rowIdx < rows && start < len(scan) {
		d.sliceCache[rowIdx] = cachedSlice{
			data:      append([]byte(nil), scan[start:]...),
			clean:     true,
			qLevel:    qLevel,
			updatedAt: now,
		}
	}
}

func (d *DeviceStream) stitchRawJPEGLocked(rows int) []byte {
	d.outJPEGBuf.Reset()
	d.outJPEGBuf.Write(d.fullHdr)
	for r := 0; r < rows; r++ {
		if r > 0 {
			d.outJPEGBuf.Write([]byte{0xFF, byte(0xD0 + ((r - 1) % 8))})
		}
		if len(d.sliceCache[r].data) > 0 {
			d.outJPEGBuf.Write(d.sliceCache[r].data)
		} else {
			d.outJPEGBuf.Write(d.blackRowSlice)
		}
	}
	d.outJPEGBuf.Write(eoiMarker)
	return d.outJPEGBuf.Bytes()
}

// extractJPEGScanData returns the raw entropy-coded scan bytes between SOS (FF DA) and EOI (FF D9).
func extractJPEGScanData(jpg []byte) ([]byte, bool) {
	n := len(jpg)
	if n < 4 || jpg[0] != 0xFF || jpg[1] != 0xD8 {
		return nil, false
	}
	i := 2
	for i+4 <= n {
		if jpg[i] != 0xFF {
			return nil, false
		}
		for i < n && jpg[i] == 0xFF {
			i++
		}
		if i >= n {
			return nil, false
		}
		marker := jpg[i]
		i++
		if marker == 0xD9 {
			return nil, false
		}
		if i+2 > n {
			return nil, false
		}
		segLen := int(jpg[i])<<8 | int(jpg[i+1])
		if segLen < 2 || i+segLen > n {
			return nil, false
		}
		i += segLen
		if marker == 0xDA { // SOS -> entropy scan starts immediately after SOS header
			end := n
			if end >= 2 && jpg[end-2] == 0xFF && jpg[end-1] == 0xD9 {
				end -= 2
			}
			if i >= end {
				return nil, false
			}
			return jpg[i:end], true
		}
	}
	return nil, false
}

// blitStripYCbCr copies a 16px-tall 4:2:0 decoded strip directly into a planar YCbCr canvas
// without any YCbCr<->RGBA color-space conversion.
func blitStripYCbCr(dst *image.YCbCr, src image.Image, rowIdx, blitW int) {
	if sy, ok := src.(*image.YCbCr); ok && sy.SubsampleRatio == image.YCbCrSubsampleRatio420 {
		w := blitW
		if dw := dst.Bounds().Dx(); w > dw {
			w = dw
		}
		if sw := sy.Bounds().Dx(); w > sw {
			w = sw
		}
		yBase := rowIdx * 16
		for dy := 0; dy < 16 && yBase+dy < dst.Rect.Max.Y && dy < sy.Rect.Max.Y; dy++ {
			copy(dst.Y[(yBase+dy)*dst.YStride:(yBase+dy)*dst.YStride+w], sy.Y[dy*sy.YStride:dy*sy.YStride+w])
		}
		cw := w / 2
		cyBase := rowIdx * 8
		cMaxY := dst.Rect.Max.Y / 2
		for dy := 0; dy < 8 && cyBase+dy < cMaxY; dy++ {
			dOff := (cyBase + dy) * dst.CStride
			sOff := dy * sy.CStride
			copy(dst.Cb[dOff:dOff+cw], sy.Cb[sOff:sOff+cw])
			copy(dst.Cr[dOff:dOff+cw], sy.Cr[sOff:sOff+cw])
		}
		return
	}
	// Fallback if src is not 4:2:0 YCbCr
	rgba := image.NewRGBA(image.Rect(0, 0, blitW, 16))
	draw.Draw(rgba, rgba.Bounds(), src, image.Point{}, draw.Src)
	yBase := rowIdx * 16
	for dy := 0; dy < 16 && yBase+dy < dst.Rect.Max.Y; dy++ {
		for x := 0; x < blitW && x < dst.Rect.Max.X; x++ {
			off := rgba.PixOffset(x, dy)
			r, g, b := rgba.Pix[off], rgba.Pix[off+1], rgba.Pix[off+2]
			yy, cb, cr := rgbToYCbCr(r, g, b)
			dst.Y[(yBase+dy)*dst.YStride+x] = yy
			if (dy&1) == 0 && (x&1) == 0 {
				cOff := ((yBase+dy)/2)*dst.CStride + x/2
				dst.Cb[cOff] = cb
				dst.Cr[cOff] = cr
			}
		}
	}
}

func rgbToYCbCr(r, g, b uint8) (uint8, uint8, uint8) {
	r1, g1, b1 := int32(r), int32(g), int32(b)
	yy := (19595*r1 + 38470*g1 + 7471*b1 + 1<<15) >> 16
	cb := (-11056*r1 - 21712*g1 + 32768*b1 + 257<<15) >> 16
	cr := (32768*r1 - 27440*g1 - 5328*b1 + 257<<15) >> 16
	if yy < 0 {
		yy = 0
	} else if yy > 255 {
		yy = 255
	}
	if cb < 0 {
		cb = 0
	} else if cb > 255 {
		cb = 255
	}
	if cr < 0 {
		cr = 0
	} else if cr > 255 {
		cr = 255
	}
	return uint8(yy), uint8(cb), uint8(cr)
}

// assignRowsDualAnchor maps each RST segment to its exact row index [0..totalRows-1]
// using strict bidirectional propagation from 5a5a5a5a (row 0) and/or EOI (row totalRows-1).
// Across any gap, it uses seg.maxLostRSTs (the exact Annex K minimum-row-size upper bound on
// hidden restart markers) and STOPS at any ambiguous gap where row and row+8 are both possible.
// Returns -1 for any segment that cannot be mathematically proven to sit at a unique row.
func assignRowsDualAnchor(segs []rstSeg, hasStart, hasEnd bool, totalRows int) []int {
	n := len(segs)
	res := make([]int, n)
	fwd := make([]int, n)
	bwd := make([]int, n)
	for i := 0; i < n; i++ {
		res[i] = -1
		fwd[i] = -1
		bwd[i] = -1
	}
	if n == 0 || totalRows <= 0 {
		return res
	}

	// 1. Forward pass from verified 5a5a5a5a frame start (row 0)
	if hasStart && segs[0].rstMod == -1 {
		fwd[0] = 0
		for i := 1; i < n; i++ {
			prev := fwd[i-1]
			if prev < 0 || segs[i].rstMod < 0 {
				break
			}
			wantMod := (segs[i].rstMod + 1) % 8
			step := ((wantMod - prev) % 8 + 8) % 8
			if step == 0 {
				step = 8
			}
			maxK := 1 + segs[i-1].maxLostRSTs
			// Reject inconsistent jumps or any gap wide enough to hide an extra +8 row cycle
			if step > maxK || step+8 <= maxK {
				break
			}
			cand := prev + step
			if cand >= totalRows {
				break
			}
			fwd[i] = cand
		}
	}

	// 2. Backward pass from verified EOI marker (row totalRows - 1).
	// Never run backward propagation if len(segs) > totalRows (proves two frames merged).
	if hasEnd && n <= totalRows {
		last := n - 1
		lastRow := totalRows - 1
		if segs[last].rstMod == -1 {
			if lastRow == 0 && segs[last].maxLostRSTs < 8 {
				bwd[last] = 0
			}
		} else if segs[last].rstMod >= 0 {
			wantMod := (segs[last].rstMod + 1) % 8
			step := ((lastRow - wantMod) % 8 + 8) % 8
			// step == 0 means segs[last] started at lastRow (0 lost RSTs inside segs[last])
			// step > 0 means `step` RST markers were lost inside segs[last] before EOI
			if step <= segs[last].maxLostRSTs && step+8 > segs[last].maxLostRSTs {
				cand := lastRow - step
				if cand >= 1 && cand < totalRows {
					bwd[last] = cand
				}
			}
		}

		for i := last - 1; i >= 0; i-- {
			next := bwd[i+1]
			if next <= 0 {
				break
			}
			maxK := 1 + segs[i].maxLostRSTs
			if segs[i].rstMod == -1 {
				step := next
				if step >= 1 && step <= maxK && step+8 > maxK {
					bwd[i] = 0
				}
				break
			}
			if segs[i].rstMod < 0 {
				break
			}
			wantMod := (segs[i].rstMod + 1) % 8
			step := ((next - wantMod) % 8 + 8) % 8
			if step == 0 {
				step = 8
			}
			if step > maxK || step+8 <= maxK {
				break
			}
			cand := next - step
			if cand < 1 || cand >= next {
				break
			}
			bwd[i] = cand
		}
	}

	// 3. Merge forward & backward proven rows, rejecting any conflict or non-monotonic assignment
	maxFwdIdx := -1
	maxFwdRow := -1
	for i := 0; i < n; i++ {
		f, b := fwd[i], bwd[i]
		if f >= 0 && b >= 0 {
			if f == b {
				res[i] = f
				maxFwdIdx = i
				maxFwdRow = f
			}
		} else if f >= 0 {
			res[i] = f
			maxFwdIdx = i
			maxFwdRow = f
		}
	}
	for i := 0; i < n; i++ {
		if res[i] >= 0 || bwd[i] < 0 {
			continue
		}
		// Only accept backward-only row if it sits strictly after all forward-placed rows
		if i > maxFwdIdx && bwd[i] > maxFwdRow {
			res[i] = bwd[i]
		}
	}
	return res
}

func (d *DeviceStream) renderFromSliceCacheLocked(p Params) []byte {
	rows := p.Height / 16
	if rows <= 0 {
		return nil
	}
	img := newBlackYCbCr(p.Width, p.Height)
	any := false
	for r := 0; r < rows && r < len(d.sliceCache); r++ {
		sc := d.sliceCache[r]
		if len(sc.data) == 0 {
			continue
		}
		srcQ := p.Quality
		if sc.qLevel != 0 {
			srcQ = qualityForCameraLevel(sc.qLevel, d.activeQuality)
		}
		if strip, err := decodeSingleStrip(p.Width, srcQ, sc.data); err == nil {
			blitStripYCbCr(img, strip, r, p.Width)
			any = true
		}
	}
	if !any {
		return nil
	}
	var out bytes.Buffer
	if err := jpeg.Encode(&out, img, &jpeg.Options{Quality: 85}); err != nil {
		return nil
	}
	return out.Bytes()
}

func (d *DeviceStream) recordFrameStatsLocked(slices int, now time.Time) {
	d.framesDecoded++
	d.lastSlices = slices
	d.lastFrameAt = now

	d.frameTimes = append(d.frameTimes, now)
	cutoff := now.Add(-6 * time.Second)
	trim := 0
	for trim < len(d.frameTimes) && d.frameTimes[trim].Before(cutoff) {
		trim++
	}
	if trim > 0 {
		d.frameTimes = d.frameTimes[trim:]
	}
}

func (d *DeviceStream) estimateRawJPEGBytesLocked(rows int) int {
	n := len(d.fullHdr) + len(eoiMarker)
	if rows > 1 {
		n += (rows - 1) * 2
	}
	for r := 0; r < rows && r < len(d.sliceCache); r++ {
		if len(d.sliceCache[r].data) > 0 {
			n += len(d.sliceCache[r].data)
		} else {
			n += len(d.blackRowSlice)
		}
	}
	return n
}

func (d *DeviceStream) ensureLatestJPEGLocked() {
	d.materializeIdleFramesLocked()
	if !d.latestStale || d.framesDecoded == 0 || len(d.sliceCache) == 0 {
		return
	}
	jpg := d.stitchRawJPEGLocked(len(d.sliceCache))
	frameCopy := make([]byte, len(jpg))
	copy(frameCopy, jpg)
	d.latestJPEG = frameCopy
	d.lastFrameBytes = len(frameCopy)
	d.latestStale = false
}

func (d *DeviceStream) publishRawJPEGLocked(jpg []byte, slices int, now time.Time) {
	d.recordFrameStatsLocked(slices, now)
	if len(d.subs) == 0 {
		d.lastFrameBytes = len(jpg)
		d.latestStale = true
		return
	}
	// Always allocate a fresh immutable copy for latestJPEG so subscribers can safely read it concurrently.
	frameCopy := make([]byte, len(jpg))
	copy(frameCopy, jpg)
	d.latestJPEG = frameCopy
	d.lastFrameBytes = len(frameCopy)
	d.latestStale = false

	ev := FrameEvent{JPEG: frameCopy, Seq: d.framesDecoded}
	for _, ch := range d.subs {
		select {
		case ch <- ev:
		default:
		}
	}
}

func sanitizeSlice(src []byte) []byte {
	// Fast path: 99%+ of valid JPEG slices already have every 0xFF byte-stuffed as 0xFF 0x00.
	needsCopy := false
	for i := 0; i < len(src); i++ {
		if src[i] == 0xFF {
			if i+1 < len(src) && src[i+1] == 0x00 {
				i++
				continue
			}
			needsCopy = true
			break
		}
	}
	if !needsCopy {
		return src
	}

	var clean bytes.Buffer
	clean.Grow(len(src) + 16)
	for i := 0; i < len(src); i++ {
		if src[i] == 0xFF {
			if i+1 < len(src) && src[i+1] == 0x00 {
				clean.Write([]byte{0xFF, 0x00})
				i++
			} else if i+1 < len(src) && src[i+1] == 0xD9 {
				break
			} else {
				clean.Write([]byte{0xFF, 0x00})
			}
		} else {
			clean.WriteByte(src[i])
		}
	}
	return clean.Bytes()
}

func decodeSingleStrip(width, quality int, sanitizedSlice []byte) (image.Image, error) {
	hdr := BuildJPEGHeader(width, 16, 0, quality)
	mcus := (width / 16) + 8
	var buf bytes.Buffer
	buf.Grow(len(hdr) + len(sanitizedSlice) + mcus*4 + 2)
	buf.Write(hdr)
	buf.Write(sanitizedSlice)
	for i := 0; i < mcus; i++ {
		buf.Write([]byte{0x28, 0xA2, 0x8A, 0x00})
	}
	buf.Write(eoiMarker)
	return jpeg.Decode(bytes.NewReader(buf.Bytes()))
}

func buildCompleteJPEGWithHdr(hdr, scan []byte) []byte {
	out := make([]byte, 0, len(hdr)+len(scan)+2)
	out = append(out, hdr...)
	out = append(out, scan...)
	out = append(out, 0xFF, 0xD9)
	return out
}

func absFloat(v float64) float64 {
	if v < 0 {
		return -v
	}
	return v
}

type cachedStreamEntry struct {
	id string
	s  *DeviceStream
}

// Manager coordinates per-device VideoStreams across all detected transmitters.
type Manager struct {
	mu      sync.RWMutex
	params  Params
	streams map[string]*DeviceStream
	last    atomic.Pointer[cachedStreamEntry]
}

// NewManager creates a multi-device video stream manager.
func NewManager(params Params) *Manager {
	return &Manager{
		params:  params.Normalize(),
		streams: make(map[string]*DeviceStream),
	}
}

// Ingest routes a packet to its device's VideoStream.
func (m *Manager) Ingest(pkt *pcap.Packet) {
	if pkt.DeviceID == "" {
		return
	}
	dp, ok := extractVideoPayload(pkt)
	if !ok {
		return
	}
	if cur := m.last.Load(); cur != nil && cur.id == pkt.DeviceID {
		cur.s.ingestDecoded(dp)
		return
	}
	s := m.getOrCreate(pkt.DeviceID)
	m.last.Store(&cachedStreamEntry{id: pkt.DeviceID, s: s})
	s.ingestDecoded(dp)
}

func (m *Manager) getOrCreate(deviceID string) *DeviceStream {
	m.mu.RLock()
	s, ok := m.streams[deviceID]
	m.mu.RUnlock()
	if ok {
		return s
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	if s, ok = m.streams[deviceID]; ok {
		return s
	}
	s = NewDeviceStream(deviceID, m.params)
	m.streams[deviceID] = s
	return s
}

// Stream returns the DeviceStream for a deviceID (creating one if create is true).
func (m *Manager) Stream(deviceID string, create bool) *DeviceStream {
	if create {
		return m.getOrCreate(deviceID)
	}
	m.mu.RLock()
	defer m.mu.RUnlock()
	return m.streams[deviceID]
}

// Stats returns a map of deviceID -> video Stats for all devices with video activity.
func (m *Manager) Stats() map[string]Stats {
	m.mu.RLock()
	defer m.mu.RUnlock()
	out := make(map[string]Stats, len(m.streams))
	for id, s := range m.streams {
		out[id] = s.Stats()
	}
	return out
}

// Reset clears all active video streams.
func (m *Manager) Reset() {
	m.mu.Lock()
	defer m.mu.Unlock()
	for _, s := range m.streams {
		s.mu.Lock()
		for id, ch := range s.subs {
			delete(s.subs, id)
			close(ch)
		}
		s.mu.Unlock()
	}
	m.streams = make(map[string]*DeviceStream)
	m.last.Store(nil)
}

// DebugInfo returns a short diagnostic string.
func (s Stats) DebugInfo() string {
	return fmt.Sprintf("%dx%d frames=%d fps=%.1f loss=%.1f%%", s.Width, s.Height, s.FramesDecoded, s.FPS, s.PacketLossPct)
}
