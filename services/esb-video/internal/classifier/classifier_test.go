package classifier

import (
	"encoding/hex"
	"testing"
	"time"

	"esb-monitor/internal/pcap"
)

func mustParseFrame(t *testing.T, hexStr string, ts time.Time) *pcap.Packet {
	t.Helper()
	b, err := hex.DecodeString(hexStr)
	if err != nil {
		t.Fatalf("hex decode: %v", err)
	}
	p, err := pcap.ParseESBFrame(b)
	if err != nil {
		t.Fatalf("ParseESBFrame: %v", err)
	}
	p.ReceivedAt = ts
	return p
}

func TestClassifierSeparatesVideoTXFromHIDAndNoise(t *testing.T) {
	tr := NewTracker(DefaultConfig())
	base := time.Now().UTC()

	// Feed 16 FHSS video transmitter packets across 4 pipes and multiple channels + bimodal RSSI peers.
	vtxFrames := []string{
		"010a051b03b6a10228951f005695a9a9cf000fa5a51400ebff056a9e01fe0380090900ef54162a1900391109000000340c",
		"0117051b03b6a10283891f005695a9a9cc001e5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a",
		"012c051b03d3a102e6421f005695a9a9cd000fa5a55400abff059f6a0100072d0300aaaaaaaaaaaaaaaaaaaaaa56555555",
		"013a051b03d3a1024d5e1f005695a9a9ce002d555555555555555555555555555515000000090023bba33e000000000000",
	}
	for i := 0; i < 20; i++ {
		pkt := mustParseFrame(t, vtxFrames[i%len(vtxFrames)], base.Add(time.Duration(i)*2*time.Millisecond))
		tr.Ingest(pkt)
	}

	// Feed 20 Logitech Unifying HID mouse/ACK packets on ch 79.
	hidFrames := []string{
		"014f051303c9a10260aa05004a579fff0800004000219f",
		"014f051303caa10259f800004a579fff0800",
		"014f051301c8a10212340a004a579fff080000c20000ffffff000041",
	}
	for i := 0; i < 21; i++ {
		pkt := mustParseFrame(t, hidFrames[i%len(hidFrames)], base.Add(time.Duration(i)*5*time.Millisecond))
		if tr.Ingest(pkt) {
			t.Fatalf("expected HID packet #%d to be filtered out", i)
		}
	}

	// Feed single-packet CRC false-positive noise.
	noisePkt := mustParseFrame(t, "0143041300baa102a3cd1700700fad460000982aab4ad4d4e6d148483834015a4c7f08e94d04fd2ace", base)
	if tr.Ingest(noisePkt) {
		t.Fatalf("expected single-packet noise to be filtered out")
	}

	stats, videoDevs := tr.Snapshot(false)
	if stats.VideoTXDevices != 1 {
		t.Fatalf("expected 1 video TX device, got %d", stats.VideoTXDevices)
	}
	if stats.FilteredHIDDevices != 1 {
		t.Fatalf("expected 1 filtered HID device, got %d", stats.FilteredHIDDevices)
	}
	if stats.FilteredNoiseCount != 1 {
		t.Fatalf("expected 1 filtered noise device, got %d", stats.FilteredNoiseCount)
	}
	if len(videoDevs) != 1 {
		t.Fatalf("expected Snapshot(false) to return 1 device, got %d", len(videoDevs))
	}

	v := videoDevs[0]
	if v.DisplayAddr != "56:95:a9:a9:cc..cf" {
		t.Fatalf("expected coalesced pipe address 56:95:a9:a9:cc..cf, got %s", v.DisplayAddr)
	}
	if v.Confidence < 80 {
		t.Fatalf("expected high confidence >= 80, got %d (%v)", v.Confidence, v.Reasons)
	}
	if len(v.Peers) != 2 {
		t.Fatalf("expected 2 bimodal RSSI peers, got %d", len(v.Peers))
	}
}

func TestClassifierRecognizesShockBurstVideoBurst(t *testing.T) {
	tr := NewTracker(DefaultConfig())
	base := time.Now().UTC()

	sbFrame := "0117051100b8a1025eaf20005695a9a9cf00d3a00231e590213f31e011d6a7e132103339ea4fad3e08ca032370474cf527da"
	var matched bool
	for i := 0; i < 8; i++ {
		pkt := mustParseFrame(t, sbFrame, base.Add(time.Duration(i)*time.Millisecond))
		matched = tr.Ingest(pkt)
	}
	if !matched {
		t.Fatalf("expected ShockBurst 32B video transmitter to match")
	}
	_, devs := tr.Snapshot(false)
	if len(devs) != 1 || devs[0].ActiveMode != "Live JPEG Video Stream" {
		t.Fatalf("unexpected ShockBurst device summary: %+v", devs)
	}
}

func TestClassifierSuppressesPreambleShiftGhostsAndAllowsRealSecondTX(t *testing.T) {
	tr := NewTracker(DefaultConfig())
	base := time.Now().UTC()

	// Primary camera: 56:95:a9:a9:cc..cf (600 packets at high rate)
	makePkt := func(addr []byte, ch uint8, flags uint8, ts time.Time) *pcap.Packet {
		raw := make([]byte, 50)
		raw[0] = 0x01
		raw[1] = ch
		raw[2] = uint8(len(addr))
		raw[3] = flags
		raw[5] = 0xbf // -65 dBm
		raw[6] = 0xa1 // -95 dBm
		raw[7] = 2
		raw[10] = 32
		copy(raw[12:], addr)
		p, err := pcap.ParseESBFrame(raw)
		if err != nil {
			t.Fatal(err)
		}
		p.ReceivedAt = ts
		return p
	}

	for i := 0; i < 600; i++ {
		addr := []byte{0x56, 0x95, 0xa9, 0xa9, byte(0xcc + (i & 3))}
		tr.Ingest(makePkt(addr, uint8(44+(i%5)), pcap.FlagCRC16|pcap.FlagESB|pcap.FlagHaveDBM|pcap.FlagVideo257, base.Add(time.Duration(i)*200*time.Microsecond)))
	}

	// Feed all 4 real-world preamble-shift ghosts from the live capture:
	//   ab:4a:54:d4:e6..e7 (>>1 + 1 bit flip), ab:4a:d4:d4:e6 (>>1), 55:a5:6a:6a:73 (>>2), 55:a5:6a (3B >>2)
	ghosts := [][]byte{
		{0xab, 0x4a, 0x54, 0xd4, 0xe6},
		{0xab, 0x4a, 0x54, 0xd4, 0xe7},
		{0xab, 0x4a, 0xd4, 0xd4, 0xe6},
		{0x55, 0xa5, 0x6a, 0x6a, 0x73},
		{0x55, 0xa5, 0x6a},
	}
	for _, g := range ghosts {
		for i := 0; i < 8; i++ {
			if tr.Ingest(makePkt(g, uint8(44+i), pcap.FlagCRC16|pcap.FlagHaveDBM, base.Add(time.Duration(i)*10*time.Millisecond))) {
				t.Fatalf("expected preamble-shift ghost %x to be suppressed", g)
			}
		}
	}

	// Feed a sparse unrelated 5-packet CRC collision at 1 pkt/s (peak < 12 pkt/s -> must NOT be video_tx)
	sparseAddr := []byte{0x12, 0x34, 0x56, 0x78, 0x90}
	for i := 0; i < 5; i++ {
		if tr.Ingest(makePkt(sparseAddr, uint8(10+i), pcap.FlagCRC16|pcap.FlagHaveDBM, base.Add(time.Duration(i)*2*time.Second))) {
			t.Fatalf("expected low-rate sparse device to not match video_tx")
		}
	}

	// Feed a legitimate second camera on a distinct address (c8:21:7a:44:10..13) at high rate -> MUST match!
	for i := 0; i < 30; i++ {
		addr := []byte{0xc8, 0x21, 0x7a, 0x44, byte(0x10 + (i & 3))}
		tr.Ingest(makePkt(addr, uint8(20+(i%4)), pcap.FlagCRC16|pcap.FlagESB|pcap.FlagHaveDBM|pcap.FlagVideo257, base.Add(time.Duration(i)*2*time.Millisecond)))
	}

	stats, videoDevs := tr.Snapshot(false)
	if stats.VideoTXDevices != 2 || len(videoDevs) != 2 {
		t.Fatalf("expected exactly 2 legitimate video TX devices, got %d (%+v)", len(videoDevs), videoDevs)
	}
}
