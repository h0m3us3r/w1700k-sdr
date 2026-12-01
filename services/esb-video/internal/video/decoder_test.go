package video

import (
	"bytes"
	"encoding/hex"
	"image"
	"image/color"
	"image/jpeg"
	"testing"
	"time"

	"esb-monitor/internal/pcap"
)

func TestExtractAndDecodeRealVideoFrames(t *testing.T) {
	// Real captured ShockBurst 32B video start packet (shifted 1 bit: 5a 5a 5a 5a f4 0b 00 ff f0 c3 f2...)
	rawStart, err := hex.DecodeString("0130051100bda1028c1420005695a9a9cd009d2d2d2d2d7a05807ff861f950a9169829e2801453c530548b400e14a29053c0")
	if err != nil {
		t.Fatal(err)
	}
	pktStart, err := pcap.ParseESBFrame(rawStart)
	if err != nil {
		t.Fatal(err)
	}
	pktStart.DeviceID = "56:95:a9:a9:cc/38"
	pktStart.Timestamp = 2033.832073
	pktStart.ReceivedAt = time.Now().UTC()

	dp, ok := extractVideoPayload(pktStart)
	if !ok {
		t.Fatal("expected extractVideoPayload to succeed")
	}
	if !dp.isVideo || dp.seq != 0x3a {
		t.Fatalf("expected video start seq=0x3a, got isVideo=%v seq=0x%02x data=%x", dp.isVideo, dp.seq, dp.data[:12])
	}
	if !bytes.Equal(dp.data[:10], []byte{0x5a, 0x5a, 0x5a, 0x5a, 0xf4, 0x0b, 0x00, 0xff, 0xf0, 0xc3}) {
		t.Fatalf("unexpected decoded video header: %x", dp.data[:10])
	}

	// Verify feeding packets + EOI produces a valid decodable JPEG frame
	mgr := NewManager(DefaultParams())
	mgr.Ingest(pktStart)

	// Feed 10 continuation packets with incrementing sequence numbers
	rawCont, _ := hex.DecodeString("0130051100bda102567820005695a9a9cf009e02a0a95050a29ea2801ca2a54a6815320a00722d4aab420a781400805380a5")
	for i := 0; i < 10; i++ {
		buf := append([]byte(nil), rawCont...)
		// Set shifted sequence number in buf[18] (top 7 bits of seq after leading 1)
		buf[18] = byte(0x80 | ((0x3b + i) >> 1))
		buf[19] = (buf[19] & 0x7f) | byte(((0x3b + i) & 1) << 7)
		p, _ := pcap.ParseESBFrame(buf)
		p.DeviceID = pktStart.DeviceID
		p.Timestamp = pktStart.Timestamp + float64(i+1)*0.000161
		p.ReceivedAt = time.Now().UTC()
		mgr.Ingest(p)
	}
	// Trigger finalize with an audio sync packet (a5a5a5a5)
	rawAud, _ := hex.DecodeString("0130051100bda102123420005695a9a9ce00e5d2d2d2d2916e807fabab2aeaebe8aaeae8ebeb6ee96868ebe8e8ea6a6a6aaa")
	pAud, _ := pcap.ParseESBFrame(rawAud)
	pAud.DeviceID = pktStart.DeviceID
	pAud.Timestamp = pktStart.Timestamp + 0.02
	pAud.ReceivedAt = time.Now().UTC()
	mgr.Ingest(pAud)

	st := mgr.Stream(pktStart.DeviceID, false)
	if st == nil {
		t.Fatal("expected stream to exist")
	}
	st.Flush()
	jpg := st.LatestFrame(nil)
	if len(jpg) == 0 {
		t.Fatal("expected decoded JPEG bytes")
	}
	img, err := jpeg.Decode(bytes.NewReader(jpg))
	if err != nil {
		t.Fatalf("output JPEG failed to decode: %v", err)
	}
	if img.Bounds().Dx() != DefaultWidth || img.Bounds().Dy() != DefaultHeight {
		t.Fatalf("unexpected JPEG dimensions: %v", img.Bounds())
	}
}

func TestExtractNative257BitFlags0x33(t *testing.T) {
	// Real captured flags=0x33 byte-aligned video packet from patched sniffer
	raw, err := hex.DecodeString("0134053300baa102123420005695a9a9cd00015a5a5a5aed1200fff0c3f2b14e029a29e2801453c530548b400e14a29053c0")
	if err != nil {
		t.Fatal(err)
	}
	pkt, err := pcap.ParseESBFrame(raw)
	if err != nil {
		t.Fatal(err)
	}
	if pkt.Decoded.Kind != "video_start" || pkt.Mode != "ESB Video 257b" {
		t.Fatalf("unexpected 0x33 decode: mode=%s decoded=%+v", pkt.Mode, pkt.Decoded)
	}
	dp, ok := extractVideoPayload(pkt)
	if !ok || dp.aligned != "native_257b" || dp.seq != 0x01 || !dp.isVideo {
		t.Fatalf("unexpected 0x33 video extraction: ok=%v dp=%+v", ok, dp)
	}
}

func TestReorderBufferEliminatesInterleavedLoss(t *testing.T) {
	mgr := NewManager(DefaultParams())
	baseHex := "0134053300baa102123420005695a9a9cd0000112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"
	baseRaw, _ := hex.DecodeString(baseHex)

	// Simulate two interleaved sniffer threads off by 4.8ms (seq 10..15 interleaved with seq 16..21)
	order := []int{10, 16, 11, 17, 12, 18, 13, 19, 14, 20, 15, 21}
	for _, seq := range order {
		raw := append([]byte(nil), baseRaw...)
		raw[18] = byte(seq)
		p, _ := pcap.ParseESBFrame(raw)
		p.DeviceID = "56:95:a9:a9:cc/38"
		p.Timestamp = 100.0 + float64(seq)*0.000161
		p.ReceivedAt = time.Now().UTC()
		mgr.Ingest(p)
	}
	st := mgr.Stream("56:95:a9:a9:cc/38", false)
	st.Flush()
	stats := st.Stats()
	if stats.PacketLossPct != 0 {
		t.Fatalf("expected 0%% loss after timestamp reordering, got %.1f%%", stats.PacketLossPct)
	}
}

func TestCountCleanMCUs420AndDualAnchor(t *testing.T) {
	// 30 neutral 4:2:0 MCUs (0x28 0xA2 0x8A 0x00 each = 4 Y + 1 Cb + 1 Cr zero-delta blocks)
	var row bytes.Buffer
	for i := 0; i < 30; i++ {
		row.Write([]byte{0x28, 0xA2, 0x8A, 0x00})
	}
	mcus, rem, invalid := CountCleanMCUs420(row.Bytes(), 32)
	if invalid || mcus != 30 || rem != 0 {
		t.Fatalf("expected (30, 0, false), got (%d, %d, %v)", mcus, rem, invalid)
	}

	// Verify backward EOI anchoring when 5a5a5a5a was dropped:
	// RST5 -> row 14, RST6 -> row 15, RST7..EOI -> row 16
	segs := []rstSeg{
		{unwPkt: 10, endPkt: 45, rstMod: 5, clean: true, terminated: true, maxLostRSTs: 0},
		{unwPkt: 45, endPkt: 80, rstMod: 6, clean: true, terminated: true, maxLostRSTs: 0},
		{unwPkt: 80, endPkt: 115, rstMod: 7, clean: true, terminated: true, maxLostRSTs: 0},
	}
	got := assignRowsDualAnchor(segs, false, true, 17)
	want := []int{14, 15, 16}
	for i := range want {
		if got[i] != want[i] {
			t.Fatalf("backward anchor row[%d]: want %d, got %d (all=%v)", i, want[i], got[i], got)
		}
	}
}

func TestDualAnchorBidirectionalUnevenRowsAndBlackout(t *testing.T) {
	// High-contrast scene: dark top rows (5 pkts/row), bright bottom rows (35 pkts/row),
	// with a huge mid-frame blackout (maxLostRSTs=12, ambiguous) between row 3 and row 13!
	// Forward pass must place rows 0..3; backward pass must place rows 13..16; ZERO +/-8 misplacements!
	segs := []rstSeg{
		{unwPkt: 0, endPkt: 5, rstMod: -1, clean: true, terminated: true, maxLostRSTs: 0},
		{unwPkt: 5, endPkt: 10, rstMod: 0, clean: true, terminated: true, maxLostRSTs: 0},
		{unwPkt: 10, endPkt: 15, rstMod: 1, clean: true, terminated: true, maxLostRSTs: 0},
		{unwPkt: 15, endPkt: 200, rstMod: 2, clean: false, terminated: true, maxLostRSTs: 12}, // blackout eats rows 4..12
		{unwPkt: 200, endPkt: 235, rstMod: 4, clean: true, terminated: true, maxLostRSTs: 0},
		{unwPkt: 235, endPkt: 270, rstMod: 5, clean: true, terminated: true, maxLostRSTs: 0},
		{unwPkt: 270, endPkt: 305, rstMod: 6, clean: true, terminated: true, maxLostRSTs: 0},
		{unwPkt: 305, endPkt: 340, rstMod: 7, clean: true, terminated: true, maxLostRSTs: 0},
	}
	got := assignRowsDualAnchor(segs, true, true, 17)
	want := []int{0, 1, 2, 3, 13, 14, 15, 16}
	for i := range want {
		if got[i] != want[i] {
			t.Fatalf("bidirectional row[%d]: want %d, got %d (all=%v)", i, want[i], got[i], got)
		}
	}

	// Same blackout WITHOUT EOI: rows after the ambiguous blackout MUST return -1 (never misplace by +/-8!)
	gotNoEOI := assignRowsDualAnchor(segs, true, false, 17)
	wantNoEOI := []int{0, 1, 2, 3, -1, -1, -1, -1}
	for i := range wantNoEOI {
		if gotNoEOI[i] != wantNoEOI[i] {
			t.Fatalf("forward-only ambiguous row[%d]: want %d, got %d (all=%v)", i, wantNoEOI[i], gotNoEOI[i], gotNoEOI)
		}
	}
}

func TestHighDetailFrameExceeding400PacketsNotTruncated(t *testing.T) {
	// Build a 17-row 480x272 scan exceeding 400 packets (~17 KB) and verify all 17 rows decode cleanly.
	var scan bytes.Buffer
	st := NewDeviceStream("56:95:a9:a9:cc/38", DefaultParams())
	baseHdr := []byte{0x01, 0x34, 0x05, 0x33, 0x00, 0xba, 0xa1, 0x02, 0x12, 0x34, 0x20, 0x00, 0x56, 0x95, 0xa9, 0xa9, 0xcd, 0x00}

	// Build 17 valid 30-MCU rows using a valid Annex K non-zero AC pattern so each row is ~800 bytes (~26 pkts/row => 440+ pkts!)
	// In Annex K:
	//   Y block: DC=0 (00) + AC(0x01, val=1 => 00 1) repeated 20 times + EOB (1010) = 2 + 60 + 4 = 66 bits
	//   4 Y blocks = 264 bits, 2 Chr blocks: DC=0 (00) + EOB (00) = 8 bits => 272 bits = 34 bytes/MCU!
	//   30 MCUs = 1020 bytes/row (~33 packets/row * 17 rows = 560 packets!!).
	var rowBytes bytes.Buffer
	for m := 0; m < 30; m++ {
		var bits uint64
		nbits := 0
		emit := func(v uint64, n int) {
			bits = (bits << n) | v
			nbits += n
			for nbits >= 8 {
				nbits -= 8
				b := byte((bits >> nbits) & 0xff)
				rowBytes.WriteByte(b)
				if b == 0xff {
					rowBytes.WriteByte(0x00)
				}
			}
		}
		for y := 0; y < 4; y++ {
			emit(0b00, 2) // Y DC diff = 0
			for ac := 0; ac < 20; ac++ {
				emit(0b001, 3) // Y AC sym 0x01 (code 00) + 1-bit sign=1
			}
			emit(0b1010, 4) // Y AC EOB
		}
		for c := 0; c < 2; c++ {
			emit(0b00, 2) // C DC diff = 0
			emit(0b00, 2) // C AC EOB
		}
	}
	singleRow := rowBytes.Bytes()
	if mcus, rem, inv := CountCleanMCUs420(singleRow, 32); inv || mcus != 30 || rem != 0 {
		t.Fatalf("synthetic row invalid: mcus=%d rem=%d inv=%v", mcus, rem, inv)
	}

	scan.Write([]byte{0x5a, 0x5a, 0x5a, 0x5a, 0x79, 0x86, 0x01, 0xfe, 0xf0, 0xc3})
	for r := 0; r < 17; r++ {
		if r > 0 {
			scan.Write([]byte{0xff, byte(0xd0 + ((r - 1) % 8))})
		}
		scan.Write(singleRow)
	}
	scan.Write([]byte{0xff, 0xd9})

	stream := scan.Bytes()
	totalPkts := (len(stream) + 30) / 31
	if totalPkts <= 400 {
		t.Fatalf("expected >400 packets for high-detail frame test, got %d", totalPkts)
	}

	now := time.Now().UTC()
	for i := 0; i < totalPkts; i++ {
		off := i * 31
		end := off + 31
		if end > len(stream) {
			end = len(stream)
		}
		chunk := make([]byte, 31)
		copy(chunk, stream[off:end])

		raw := make([]byte, 0, 50)
		raw = append(raw, baseHdr...)
		raw = append(raw, byte(i&0xff))
		raw = append(raw, chunk...)
		pkt, err := pcap.ParseESBFrame(raw)
		if err != nil {
			t.Fatal(err)
		}
		pkt.DeviceID = "56:95:a9:a9:cc/38"
		pkt.Timestamp = 100.0 + float64(i)*0.000161
		pkt.ReceivedAt = now
		st.Ingest(pkt)
	}
	st.Flush()

	stats := st.Stats()
	if stats.FramesDecoded != 1 || stats.LastSlices != 17 {
		t.Fatalf("expected 1 complete 17-slice frame from %d-packet stream, got frames=%d slices=%d",
			totalPkts, stats.FramesDecoded, stats.LastSlices)
	}
}

func TestSpliceMCUs420PixelExact(t *testing.T) {
	const w, h = 480, 16
	const q = DefaultQuality
	const splitMCU = 12

	// Create two completely distinct colorful 480x16 strips
	imgA := image.NewRGBA(image.Rect(0, 0, w, h))
	imgB := image.NewRGBA(image.Rect(0, 0, w, h))
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			imgA.SetRGBA(x, y, color.RGBA{R: uint8((x * 3) & 255), G: uint8(40 + y*10), B: 200, A: 255})
			imgB.SetRGBA(x, y, color.RGBA{R: 220, G: uint8((255 - x) & 255), B: uint8(20 + y*8), A: 255})
		}
	}

	var bufA, bufB bytes.Buffer
	if err := jpeg.Encode(&bufA, imgA, &jpeg.Options{Quality: q}); err != nil {
		t.Fatal(err)
	}
	if err := jpeg.Encode(&bufB, imgB, &jpeg.Options{Quality: q}); err != nil {
		t.Fatal(err)
	}
	scanA, okA := extractJPEGScanData(bufA.Bytes())
	scanB, okB := extractJPEGScanData(bufB.Bytes())
	if !okA || !okB {
		t.Fatalf("extractJPEGScanData failed: okA=%v okB=%v", okA, okB)
	}

	spliced, ok := SpliceMCUs420(scanA, scanB, splitMCU, w/16)
	if !ok {
		t.Fatal("SpliceMCUs420 failed")
	}

	// Verify exact 30 MCUs with <= 7 trailing padding bits
	mcus, rem, inv := CountCleanMCUs420(spliced, 32)
	if inv || mcus != 30 || rem > 7 {
		t.Fatalf("spliced slice invalid: mcus=%d rem=%d inv=%v", mcus, rem, inv)
	}

	// Decode all three with identical JPEG header and assert ZERO pixel difference on BOTH halves!
	hdr := BuildJPEGHeader(w, h, 0, q)
	dec := func(scan []byte) image.Image {
		full := buildCompleteJPEGWithHdr(hdr, scan)
		img, err := jpeg.Decode(bytes.NewReader(full))
		if err != nil {
			t.Fatalf("jpeg.Decode failed: %v", err)
		}
		return img
	}
	refA := dec(scanA)
	refB := dec(scanB)
	got := dec(spliced)

	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			want := refB.At(x, y)
			if x < splitMCU*16 {
				want = refA.At(x, y)
			}
			if got.At(x, y) != want {
				t.Fatalf("pixel mismatch at (%d,%d): got=%v want=%v", x, y, got.At(x, y), want)
			}
		}
	}
}

func TestMod254TDMWrapPreservesCleanRow(t *testing.T) {
	// Verify that a 254 -> 1 sequence wrap across a 9.1ms TDM audio/control slot
	// inside a JPEG row is treated as 0 lost packets (contiguous), decoding all 17 rows cleanly!
	st := NewDeviceStream("56:95:a9:a9:cc/38", DefaultParams())
	baseHdr := []byte{0x01, 0x34, 0x05, 0x33, 0x00, 0xba, 0xa1, 0x02, 0x12, 0x34, 0x20, 0x00, 0x56, 0x95, 0xa9, 0xa9, 0xcd, 0x00}

	// Build a valid 30-MCU row (~24 packets/row => ~408 packets total, crossing 254 -> 1 mid-row!)
	singleRow := buildBlackRowSlice(DefaultWidth, DefaultQuality)
	// Pad with a valid 30-MCU high-detail row so frame exceeds 254 packets
	var rowBytes bytes.Buffer
	for m := 0; m < 30; m++ {
		var bits uint64
		nbits := 0
		emit := func(v uint64, n int) {
			bits = (bits << n) | v
			nbits += n
			for nbits >= 8 {
				nbits -= 8
				b := byte((bits >> nbits) & 0xff)
				rowBytes.WriteByte(b)
				if b == 0xff {
					rowBytes.WriteByte(0x00)
				}
			}
		}
		for y := 0; y < 4; y++ {
			emit(0b00, 2)
			for ac := 0; ac < 14; ac++ {
				emit(0b001, 3)
			}
			emit(0b1010, 4)
		}
		emit(0b00000000, 8)
	}
	singleRow = rowBytes.Bytes()

	var scan bytes.Buffer
	scan.Write([]byte{0x5a, 0x5a, 0x5a, 0x5a, 0x76, 0x89, 0x01, 0xfe, 0xf0, 0xc3})
	for r := 0; r < 17; r++ {
		if r > 0 {
			scan.Write([]byte{0xff, byte(0xd0 + ((r - 1) % 8))})
		}
		scan.Write(singleRow)
	}
	scan.Write([]byte{0xff, 0xd9})
	stream := scan.Bytes()
	totalPkts := (len(stream) + 30) / 31

	now := time.Now().UTC()
	ts := 100.0
	seq := 10 // starts at 10, crosses 254 -> 1 right around row 11/12!
	for i := 0; i < totalPkts; i++ {
		off := i * 31
		end := off + 31
		if end > len(stream) {
			end = len(stream)
		}
		chunk := make([]byte, 31)
		copy(chunk, stream[off:end])

		raw := make([]byte, 0, 50)
		raw = append(raw, baseHdr...)
		raw = append(raw, byte(seq))
		raw = append(raw, chunk...)
		pkt, err := pcap.ParseESBFrame(raw)
		if err != nil {
			t.Fatal(err)
		}
		pkt.DeviceID = "56:95:a9:a9:cc/38"
		pkt.Timestamp = ts
		pkt.ReceivedAt = now
		st.Ingest(pkt)

		if seq == 254 {
			seq = 1
			ts += 0.0091 // 9.1ms TDM audio/control slot!
		} else {
			seq++
			ts += 0.000161
		}
	}
	st.Flush()

	stats := st.Stats()
	if stats.FramesDecoded != 1 || stats.LastSlices != 17 || stats.PacketLossPct != 0 {
		t.Fatalf("expected 1 complete 17-slice frame with 0%% loss across 254->1 TDM wrap, got frames=%d slices=%d loss=%.1f%%",
			stats.FramesDecoded, stats.LastSlices, stats.PacketLossPct)
	}
}

func TestSkipStitchWhenNoViewersAndLazyMaterialize(t *testing.T) {
	st := NewDeviceStream("56:95:a9:a9:cc/38", DefaultParams())
	var row bytes.Buffer
	for i := 0; i < 30; i++ {
		row.Write([]byte{0x28, 0xA2, 0x8A, 0x00})
	}
	var scan bytes.Buffer
	scan.Write([]byte{0x5a, 0x5a, 0x5a, 0x5a, 0x40, 0x00, 0x00, 0xff, 0xf0, 0xc3})
	for r := 0; r < 17; r++ {
		if r > 0 {
			scan.Write([]byte{0xFF, byte(0xD0 + ((r - 1) % 8))})
		}
		scan.Write(row.Bytes())
	}
	scan.Write([]byte{0xFF, 0xD9})

	baseHdr := []byte{0x01, 0x34, 0x05, 0x33, 0x00, 0xba, 0xa1, 0x02, 0x12, 0x34, 0x20, 0x00, 0x56, 0x95, 0xa9, 0xa9, 0xcd, 0x00}
	stream := scan.Bytes()
	totalPkts := (len(stream) + 30) / 31
	now := time.Now().UTC()
	for i := 0; i < totalPkts; i++ {
		off := i * 31
		end := off + 31
		if end > len(stream) {
			end = len(stream)
		}
		chunk := make([]byte, 31)
		copy(chunk, stream[off:end])
		raw := make([]byte, 0, 50)
		raw = append(raw, baseHdr...)
		raw = append(raw, byte(1+i))
		raw = append(raw, chunk...)
		pkt, err := pcap.ParseESBFrame(raw)
		if err != nil {
			t.Fatal(err)
		}
		pkt.DeviceID = "56:95:a9:a9:cc/38"
		pkt.Timestamp = 200.0 + float64(i)*0.000161
		pkt.ReceivedAt = now
		st.Ingest(pkt)
	}
	st.Flush()

	// With 0 subscribers, frame stats are updated while latestJPEG allocation is deferred!
	st.mu.RLock()
	hasLatestBefore := len(st.latestJPEG) > 0
	staleBefore := st.latestStale
	st.mu.RUnlock()
	if hasLatestBefore || !staleBefore {
		t.Fatalf("expected deferred stitch with 0 viewers (hasLatest=%v stale=%v)", hasLatestBefore, staleBefore)
	}
	if st.Stats().FramesDecoded != 1 || st.Stats().LastFrameBytes == 0 {
		t.Fatalf("expected frame stats updated while idle: %+v", st.Stats())
	}

	// Subscribing lazily materializes a valid decodable JPEG immediately!
	id, _, initFrame := st.Subscribe()
	defer st.Unsubscribe(id)
	if len(initFrame) == 0 {
		t.Fatal("expected Subscribe() to lazily materialize initial JPEG frame")
	}
	if _, err := jpeg.Decode(bytes.NewReader(initFrame)); err != nil {
		t.Fatalf("lazily stitched JPEG failed to decode: %v", err)
	}
}
