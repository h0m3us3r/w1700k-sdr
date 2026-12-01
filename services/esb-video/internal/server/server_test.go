package server

import (
	"bytes"
	"context"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"testing"
	"time"

	"esb-monitor/internal/classifier"
	"esb-monitor/internal/pcap"
)

func TestHTTPAPIFiltersToVideoTXByDefault(t *testing.T) {
	tracker := classifier.NewTracker(classifier.DefaultConfig())
	runner := NewStreamRunner("10.77.0.1:57014", "", nil)
	srv := New(tracker, runner, nil)

	// Ingest video TX frames and HID frames.
	vtxHex := []string{
		"010a051b03b6a10228951f005695a9a9cf000fa5a51400ebff056a9e01fe0380090900ef54162a1900391109000000340c",
		"0117051b03b6a10283891f005695a9a9cc001e5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a",
		"012c051b03d3a102e6421f005695a9a9cd000fa5a55400abff059f6a0100072d0300aaaaaaaaaaaaaaaaaaaaaa56555555",
		"013a051b03d3a1024d5e1f005695a9a9ce002d555555555555555555555555555515000000090023bba33e000000000000",
	}
	hidHex := []string{
		"014f051303c9a10260aa05004a579fff0800004000219f",
		"014f051303caa10259f800004a579fff0800",
	}

	now := time.Now().UTC()
	for i := 0; i < 12; i++ {
		raw, _ := hex.DecodeString(vtxHex[i%len(vtxHex)])
		p, _ := pcap.ParseESBFrame(raw)
		p.ID = uint64(i + 1)
		p.ReceivedAt = now.Add(time.Duration(i) * time.Millisecond)
		srv.HandlePacket(p)
	}
	for i := 0; i < 10; i++ {
		raw, _ := hex.DecodeString(hidHex[i%len(hidHex)])
		p, _ := pcap.ParseESBFrame(raw)
		p.ID = uint64(100 + i)
		p.ReceivedAt = now.Add(time.Duration(i) * time.Millisecond)
		srv.HandlePacket(p)
	}

	h := srv.Handler()

	// Default /api/snapshot returns only video TX devices.
	req := httptest.NewRequest(http.MethodGet, "/api/snapshot", nil)
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("expected 200, got %d", rec.Code)
	}
	var snap SnapshotPayload
	if err := json.Unmarshal(rec.Body.Bytes(), &snap); err != nil {
		t.Fatalf("unmarshal snapshot: %v", err)
	}
	if len(snap.Devices) != 1 || !snap.Devices[0].IsVideoTX {
		t.Fatalf("expected 1 video_tx device by default, got %+v", snap.Devices)
	}
	if len(snap.Devices[0].Channels) != 4 {
		t.Fatalf("expected 4 channels array in JSON, got %v", snap.Devices[0].Channels)
	}
	if snap.Stats.FilteredHIDDevices != 1 {
		t.Fatalf("expected 1 filtered HID device in stats, got %d", snap.Stats.FilteredHIDDevices)
	}

	// /api/snapshot?all=true returns both video TX and HID devices.
	reqAll := httptest.NewRequest(http.MethodGet, "/api/snapshot?all=true", nil)
	recAll := httptest.NewRecorder()
	h.ServeHTTP(recAll, reqAll)
	var snapAll SnapshotPayload
	if err := json.Unmarshal(recAll.Body.Bytes(), &snapAll); err != nil {
		t.Fatalf("unmarshal snapshot all: %v", err)
	}
	if len(snapAll.Devices) != 2 {
		t.Fatalf("expected 2 devices with all=true, got %d", len(snapAll.Devices))
	}

	// /api/packets returns only video TX packets by default.
	reqPkts := httptest.NewRequest(http.MethodGet, "/api/packets?limit=50", nil)
	recPkts := httptest.NewRecorder()
	h.ServeHTTP(recPkts, reqPkts)
	var pkts []pcap.Packet
	if err := json.Unmarshal(recPkts.Body.Bytes(), &pkts); err != nil {
		t.Fatalf("unmarshal packets: %v", err)
	}
	if len(pkts) == 0 {
		t.Fatalf("expected matched packets, got 0")
	}
	for _, p := range pkts {
		if p.Address == "4a:57:9f:ff:08" {
			t.Fatalf("unexpected HID packet leaked into default /api/packets")
		}
	}
}

func BenchmarkFullPipeline(b *testing.B) {
	const samplePath = "/home/node/.gemini/antigravity-cli/brain/6ceca73f-d110-4eba-bdf6-81e8869b1fab/scratch/live_debug.pcap"
	pcapBytes, err := os.ReadFile(samplePath)
	if err != nil {
		b.Skipf("sample pcap not available: %v", err)
	}

	b.ResetTimer()
	for iter := 0; iter < b.N; iter++ {
		runPipelineOnce(b, pcapBytes, false)
	}
}

func BenchmarkFullPipelineWithViewer(b *testing.B) {
	const samplePath = "/home/node/.gemini/antigravity-cli/brain/6ceca73f-d110-4eba-bdf6-81e8869b1fab/scratch/live_debug.pcap"
	pcapBytes, err := os.ReadFile(samplePath)
	if err != nil {
		b.Skipf("sample pcap not available: %v", err)
	}

	b.ResetTimer()
	for iter := 0; iter < b.N; iter++ {
		runPipelineOnce(b, pcapBytes, true)
	}
}

func runPipelineOnce(b *testing.B, pcapBytes []byte, withViewer bool) {
	b.Helper()
	tracker := classifier.NewTracker(classifier.DefaultConfig())
	runner := NewStreamRunner("bench", "", nil)
	srv := New(tracker, runner, nil)

	var subID uint64
	if withViewer {
		st := srv.videoMgr.Stream("56:95:a9:a9:cc/38", true)
		var ch <-chan struct{}
		id, fch, _ := st.Subscribe()
		subID = id
		done := make(chan struct{})
		ch = done
		go func() {
			defer close(done)
			for range fch {
			}
		}()
		defer func() {
			st.Unsubscribe(subID)
			<-ch
		}()
	}

	r, err := pcap.NewReader(bytes.NewReader(pcapBytes))
	if err != nil {
		b.Fatal(err)
	}
	baseTime := time.Date(2026, 11, 28, 4, 0, 0, 0, time.UTC)
	var firstTS float64
	for {
		pkt, err := r.Next()
		if err == io.EOF || err == io.ErrUnexpectedEOF {
			break
		}
		if err != nil {
			b.Fatal(err)
		}
		if firstTS == 0 {
			firstTS = pkt.Timestamp
		}
		pkt.ReceivedAt = baseTime.Add(time.Duration((pkt.Timestamp - firstTS) * float64(time.Second)))
		srv.HandlePacket(pkt)
	}
}

func TestUnixSocketSourceAndUnitStatus(t *testing.T) {
	sockPath := filepath.Join(t.TempDir(), "esb.sock")
	ln, err := net.Listen("unix", sockPath)
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()

	vtxFrames := []string{
		"010a051b03b6a10228951f005695a9a9cf000fa5a51400ebff056a9e01fe0380090900ef54162a1900391109000000340c",
		"0117051b03b6a10283891f005695a9a9cc001e5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a",
		"012c051b03d3a102e6421f005695a9a9cd000fa5a55400abff059f6a0100072d0300aaaaaaaaaaaaaaaaaaaaaa56555555",
	}
	go func() {
		conn, err := ln.Accept()
		if err != nil {
			return
		}
		defer conn.Close()
		// Classic PCAP global header (DLT_USER0 = 147)
		var gh [24]byte
		binary.LittleEndian.PutUint32(gh[0:4], 0xa1b2c3d4)
		binary.LittleEndian.PutUint16(gh[4:6], 2)
		binary.LittleEndian.PutUint16(gh[6:8], 4)
		binary.LittleEndian.PutUint32(gh[16:20], 65535)
		binary.LittleEndian.PutUint32(gh[20:24], 147)
		_, _ = conn.Write(gh[:])
		var rh [16]byte
		binary.LittleEndian.PutUint32(rh[0:4], 1000)
		for i := 0; i < 10; i++ {
			f, _ := hex.DecodeString(vtxFrames[i%len(vtxFrames)])
			binary.LittleEndian.PutUint32(rh[4:8], uint32(i*1000))
			binary.LittleEndian.PutUint32(rh[8:12], uint32(len(f)))
			binary.LittleEndian.PutUint32(rh[12:16], uint32(len(f)))
			_, _ = conn.Write(rh[:])
			_, _ = conn.Write(f)
		}
		time.Sleep(300 * time.Millisecond)
	}()

	tracker := classifier.NewTracker(classifier.DefaultConfig())
	got := make(chan struct{}, 16)
	var srv *Server
	runner := NewStreamRunner("unix://"+sockPath, "", func(pkt *pcap.Packet) {
		srv.HandlePacket(pkt)
		got <- struct{}{}
	})
	srv = New(tracker, runner, nil)

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go runner.Run(ctx)

	for i := 0; i < 10; i++ {
		select {
		case <-got:
		case <-time.After(3 * time.Second):
			t.Fatalf("timed out waiting for packet %d over unix socket", i+1)
		}
	}

	us := srv.UnitStatus()
	if us.State != "running" || us.SourceMode != "unix" || !us.SourceConnected {
		t.Fatalf("unexpected UnitStatus: %+v", us)
	}
	if us.VideoTXDevices != 1 || us.MatchedPackets < 5 {
		t.Fatalf("expected 1 video TX and >=5 matched packets over unix socket, got %+v", us)
	}
}
