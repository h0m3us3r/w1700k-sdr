package server

import (
	"context"
	"encoding/json"
	"fmt"
	"io/fs"
	"net/http"
	"path"
	"strconv"
	"strings"
	"sync"
	"time"

	"esb-monitor/internal/classifier"
	"esb-monitor/internal/pcap"
	"esb-monitor/internal/video"
)

const (
	maxPacketBatchPerTick = 40
	packetFlushInterval   = 120 * time.Millisecond
	snapshotPushInterval  = 500 * time.Millisecond
	globalRecentLimit     = 250
)

type sseClient struct {
	id         uint64
	includeAll bool
	ch         chan sseEvent
}

type sseEvent struct {
	Name string
	Data []byte
}

// SnapshotPayload is sent periodically over SSE and returned by /api/snapshot.
type SnapshotPayload struct {
	ServerTime time.Time                  `json:"server_time"`
	UptimeSec  int64                      `json:"uptime_sec"`
	Source     SourceStatus               `json:"source"`
	Stats      classifier.StatsSnapshot   `json:"stats"`
	Devices    []classifier.DeviceSummary `json:"devices"`
	Video      map[string]video.Stats     `json:"video"`
}

type packetRing struct {
	buf   [globalRecentLimit]*pcap.Packet
	head  int
	count int
}

func (r *packetRing) push(pkt *pcap.Packet) {
	r.buf[r.head] = pkt
	r.head = (r.head + 1) % globalRecentLimit
	if r.count < globalRecentLimit {
		r.count++
	}
}

func (r *packetRing) reset() {
	r.buf = [globalRecentLimit]*pcap.Packet{}
	r.head = 0
	r.count = 0
}

// snapshotChronological returns buffered packets oldest-first.
func (r *packetRing) snapshotChronological() []*pcap.Packet {
	if r.count == 0 {
		return nil
	}
	out := make([]*pcap.Packet, r.count)
	start := (r.head - r.count + globalRecentLimit) % globalRecentLimit
	for i := 0; i < r.count; i++ {
		out[i] = r.buf[(start+i)%globalRecentLimit]
	}
	return out
}

// snapshotNewestFirst returns up to limit buffered packets newest-first.
func (r *packetRing) snapshotNewestFirst(limit int) []*pcap.Packet {
	n := r.count
	if limit > 0 && limit < n {
		n = limit
	}
	out := make([]*pcap.Packet, 0, n)
	for i := 0; i < n; i++ {
		idx := (r.head - 1 - i + globalRecentLimit) % globalRecentLimit
		out = append(out, r.buf[idx])
	}
	return out
}

// Server serves the REST API, live MJPEG video streams, SSE telemetry stream, and Angular SPA.
type Server struct {
	tracker   *classifier.Tracker
	source    *StreamRunner
	videoMgr  *video.Manager
	staticFS  fs.FS
	startedAt time.Time

	mu          sync.Mutex
	nextClient  uint64
	clients     map[uint64]*sseClient
	recentVideo packetRing
	recentAll   packetRing
	pendingVid  []*pcap.Packet
	pendingAll  []*pcap.Packet
}

// New creates a new HTTP Server backed by tracker, source, and staticFS (the built Angular SPA).
func New(tracker *classifier.Tracker, source *StreamRunner, staticFS fs.FS) *Server {
	return &Server{
		tracker:   tracker,
		source:    source,
		videoMgr:  video.NewManager(video.DefaultParams()),
		staticFS:  staticFS,
		startedAt: time.Now().UTC(),
		clients:   make(map[uint64]*sseClient),
	}
}

// HandlePacket is invoked by the StreamRunner for every parsed ESB packet.
func (s *Server) HandlePacket(pkt *pcap.Packet) {
	isVideo := s.tracker.Ingest(pkt)
	if isVideo {
		s.videoMgr.Ingest(pkt)
	}

	s.mu.Lock()
	defer s.mu.Unlock()

	hasClients := len(s.clients) > 0
	s.recentAll.push(pkt)
	if hasClients && len(s.pendingAll) < maxPacketBatchPerTick {
		s.pendingAll = append(s.pendingAll, pkt)
	}

	if isVideo {
		s.recentVideo.push(pkt)
		if hasClients && len(s.pendingVid) < maxPacketBatchPerTick {
			s.pendingVid = append(s.pendingVid, pkt)
		}
	}
}

// StartBroadcasters runs background loops that flush batched packets and snapshots to SSE clients.
func (s *Server) StartBroadcasters(ctx context.Context) {
	pktTicker := time.NewTicker(packetFlushInterval)
	snapTicker := time.NewTicker(snapshotPushInterval)

	go func() {
		defer pktTicker.Stop()
		defer snapTicker.Stop()
		for {
			select {
			case <-ctx.Done():
				return
			case <-pktTicker.C:
				s.flushPackets()
			case <-snapTicker.C:
				s.broadcastSnapshots()
			}
		}
	}()
}

// Handler builds the HTTP router for API endpoints, MJPEG video feeds, and SPA static hosting.
func (s *Server) Handler() http.Handler {
	mux := http.NewServeMux()
	mux.HandleFunc("GET /api/health", s.handleHealth)
	mux.HandleFunc("GET /api/snapshot", s.handleSnapshot)
	mux.HandleFunc("GET /api/devices", s.handleDevices)
	mux.HandleFunc("GET /api/packets", s.handlePackets)
	mux.HandleFunc("GET /api/stream", s.handleStream)
	mux.HandleFunc("GET /api/video/mjpg", s.handleVideoMJPEG)
	mux.HandleFunc("GET /api/video/frame.jpg", s.handleVideoFrame)
	mux.HandleFunc("POST /api/reset", s.handleReset)
	mux.Handle("/", s.spaHandler())

	return withCORS(mux)
}

func (s *Server) handleHealth(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, http.StatusOK, map[string]any{
		"ok":     true,
		"source": s.source.Status(),
	})
}

func (s *Server) handleSnapshot(w http.ResponseWriter, r *http.Request) {
	includeAll := parseBoolQuery(r, "all")
	writeJSON(w, http.StatusOK, s.buildSnapshot(includeAll))
}

func (s *Server) handleDevices(w http.ResponseWriter, r *http.Request) {
	includeAll := parseBoolQuery(r, "all")
	_, devs := s.tracker.Snapshot(includeAll)
	writeJSON(w, http.StatusOK, devs)
}

func (s *Server) handlePackets(w http.ResponseWriter, r *http.Request) {
	deviceID := r.URL.Query().Get("device_id")
	includeAll := parseBoolQuery(r, "all")
	limit := 100
	if raw := r.URL.Query().Get("limit"); raw != "" {
		if v, err := strconv.Atoi(raw); err == nil && v > 0 && v <= 500 {
			limit = v
		}
	}

	if deviceID != "" {
		pkts := s.tracker.DevicePackets(deviceID, limit)
		if pkts == nil {
			pkts = []*pcap.Packet{}
		}
		writeJSON(w, http.StatusOK, pkts)
		return
	}

	s.mu.Lock()
	var out []*pcap.Packet
	if includeAll {
		out = s.recentAll.snapshotNewestFirst(limit)
	} else {
		out = s.recentVideo.snapshotNewestFirst(limit)
	}
	s.mu.Unlock()

	writeJSON(w, http.StatusOK, out)
}

func parseVideoParams(r *http.Request) *video.Params {
	q := r.URL.Query()
	ws := q.Get("w")
	hs := q.Get("h")
	dris := q.Get("dri")
	qs := q.Get("q")
	if ws == "" && hs == "" && dris == "" && qs == "" {
		return nil
	}
	p := video.DefaultParams()
	if v, err := strconv.Atoi(ws); err == nil && v > 0 {
		p.Width = v
	}
	if v, err := strconv.Atoi(hs); err == nil && v > 0 {
		p.Height = v
	}
	if v, err := strconv.Atoi(dris); err == nil && v > 0 {
		p.DRI = v
	} else if ws != "" {
		p.DRI = p.Width / 16
	}
	if v, err := strconv.Atoi(qs); err == nil && v > 0 {
		p.Quality = v
	}
	norm := p.Normalize()
	return &norm
}

func (s *Server) handleVideoFrame(w http.ResponseWriter, r *http.Request) {
	deviceID := r.URL.Query().Get("device_id")
	if deviceID == "" {
		http.Error(w, "missing device_id", http.StatusBadRequest)
		return
	}
	st := s.videoMgr.Stream(deviceID, false)
	if st == nil {
		http.Error(w, "no video stream for device", http.StatusNotFound)
		return
	}
	jpg := st.LatestFrame(parseVideoParams(r))
	if len(jpg) == 0 {
		http.Error(w, "no decoded frame available yet", http.StatusNotFound)
		return
	}
	w.Header().Set("Content-Type", "image/jpeg")
	w.Header().Set("Cache-Control", "no-store")
	w.Header().Set("Content-Length", strconv.Itoa(len(jpg)))
	w.WriteHeader(http.StatusOK)
	_, _ = w.Write(jpg)
}

func (s *Server) handleVideoMJPEG(w http.ResponseWriter, r *http.Request) {
	deviceID := r.URL.Query().Get("device_id")
	if deviceID == "" {
		http.Error(w, "missing device_id", http.StatusBadRequest)
		return
	}
	flusher, ok := w.(http.Flusher)
	if !ok {
		http.Error(w, "streaming unsupported", http.StatusInternalServerError)
		return
	}

	customParams := parseVideoParams(r)
	st := s.videoMgr.Stream(deviceID, true)
	subID, ch, initFrame := st.Subscribe()
	defer st.Unsubscribe(subID)

	w.Header().Set("Content-Type", "multipart/x-mixed-replace; boundary=frame")
	w.Header().Set("Cache-Control", "no-cache, no-store, must-revalidate")
	w.Header().Set("Pragma", "no-cache")
	w.Header().Set("Connection", "keep-alive")
	w.Header().Set("X-Accel-Buffering", "no")

	writeFrame := func(jpg []byte) bool {
		if len(jpg) == 0 {
			return true
		}
		if _, err := fmt.Fprintf(w, "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %d\r\n\r\n", len(jpg)); err != nil {
			return false
		}
		if _, err := w.Write(jpg); err != nil {
			return false
		}
		if _, err := w.Write([]byte("\r\n")); err != nil {
			return false
		}
		flusher.Flush()
		return true
	}

	if customParams != nil {
		initFrame = st.LatestFrame(customParams)
	}
	if len(initFrame) > 0 {
		if !writeFrame(initFrame) {
			return
		}
	}

	ctx := r.Context()
	for {
		select {
		case <-ctx.Done():
			return
		case ev, open := <-ch:
			if !open {
				return
			}
			frame := ev.JPEG
			if customParams != nil {
				if custom := st.LatestFrame(customParams); len(custom) > 0 {
					frame = custom
				}
			}
			if !writeFrame(frame) {
				return
			}
		}
	}
}

func (s *Server) handleReset(w http.ResponseWriter, r *http.Request) {
	s.tracker.Reset()
	s.videoMgr.Reset()
	s.mu.Lock()
	s.recentVideo.reset()
	s.recentAll.reset()
	s.pendingVid = s.pendingVid[:0]
	s.pendingAll = s.pendingAll[:0]
	s.mu.Unlock()
	s.broadcastSnapshots()
	writeJSON(w, http.StatusOK, map[string]bool{"reset": true})
}

func (s *Server) handleStream(w http.ResponseWriter, r *http.Request) {
	flusher, ok := w.(http.Flusher)
	if !ok {
		http.Error(w, "streaming unsupported", http.StatusInternalServerError)
		return
	}

	includeAll := parseBoolQuery(r, "all")

	w.Header().Set("Content-Type", "text/event-stream")
	w.Header().Set("Cache-Control", "no-cache")
	w.Header().Set("Connection", "keep-alive")
	w.Header().Set("X-Accel-Buffering", "no")

	client := s.addClient(includeAll)
	defer s.removeClient(client.id)

	// Send initial snapshot + recent packet backlog immediately so UI populates with zero wait.
	if snapBytes, err := json.Marshal(s.buildSnapshot(includeAll)); err == nil {
		writeSSE(w, flusher, "snapshot", snapBytes)
	}

	s.mu.Lock()
	var backlog []*pcap.Packet
	if includeAll {
		backlog = s.recentAll.snapshotChronological()
	} else {
		backlog = s.recentVideo.snapshotChronological()
	}
	s.mu.Unlock()
	if len(backlog) > 0 {
		if pktBytes, err := json.Marshal(backlog); err == nil {
			writeSSE(w, flusher, "packets", pktBytes)
		}
	}

	keepalive := time.NewTicker(15 * time.Second)
	defer keepalive.Stop()

	ctx := r.Context()
	for {
		select {
		case <-ctx.Done():
			return
		case <-keepalive.C:
			_, _ = fmt.Fprintf(w, ": ping\n\n")
			flusher.Flush()
		case ev := <-client.ch:
			writeSSE(w, flusher, ev.Name, ev.Data)
		}
	}
}

// UnitStatus summarizes the daemon state for /run/w1700k-esb-video/status.json (read by w1700k-hubd).
type UnitStatus struct {
	State           string  `json:"state"`
	Source          string  `json:"source"`
	SourceMode      string  `json:"source_mode"`
	SourceConnected bool    `json:"source_connected"`
	Error           string  `json:"error,omitempty"`
	VideoTXDevices  int     `json:"video_tx_devices"`
	MatchedPackets  uint64  `json:"matched_packets"`
	FilteredPackets uint64  `json:"filtered_packets"`
	FramesDecoded   uint64  `json:"frames_decoded"`
	FPS             float64 `json:"fps"`
}

// UnitStatus returns a compact status payload suitable for periodic status.json emission.
func (s *Server) UnitStatus() UnitStatus {
	src := s.source.Status()
	stats, _ := s.tracker.Snapshot(false)
	vstats := s.videoMgr.Stats()
	var totalFrames uint64
	var totalFPS float64
	for _, vs := range vstats {
		totalFrames += vs.FramesDecoded
		totalFPS += vs.FPS
	}
	state := "waiting"
	errStr := src.LastError
	if src.Connected {
		state = "running"
		errStr = ""
	}
	return UnitStatus{
		State:           state,
		Source:          src.Address,
		SourceMode:      src.Mode,
		SourceConnected: src.Connected,
		Error:           errStr,
		VideoTXDevices:  stats.VideoTXDevices,
		MatchedPackets:  stats.MatchedPackets,
		FilteredPackets: stats.FilteredPackets,
		FramesDecoded:   totalFrames,
		FPS:             float64(int(totalFPS*10)) / 10.0,
	}
}

func (s *Server) buildSnapshot(includeAll bool) SnapshotPayload {
	stats, devs := s.tracker.Snapshot(includeAll)
	return SnapshotPayload{
		ServerTime: time.Now().UTC(),
		UptimeSec:  int64(time.Since(s.startedAt).Seconds()),
		Source:     s.source.Status(),
		Stats:      stats,
		Devices:    devs,
		Video:      s.videoMgr.Stats(),
	}
}

func (s *Server) addClient(includeAll bool) *sseClient {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.nextClient++
	c := &sseClient{
		id:         s.nextClient,
		includeAll: includeAll,
		ch:         make(chan sseEvent, 32),
	}
	s.clients[c.id] = c
	return c
}

func (s *Server) removeClient(id uint64) {
	s.mu.Lock()
	defer s.mu.Unlock()
	delete(s.clients, id)
}

func (s *Server) flushPackets() {
	s.mu.Lock()
	if len(s.clients) == 0 {
		s.pendingVid = s.pendingVid[:0]
		s.pendingAll = s.pendingAll[:0]
		s.mu.Unlock()
		return
	}
	vidBatch := s.pendingVid
	allBatch := s.pendingAll
	s.pendingVid = nil
	s.pendingAll = nil
	clients := make([]*sseClient, 0, len(s.clients))
	for _, c := range s.clients {
		clients = append(clients, c)
	}
	s.mu.Unlock()

	var vidJSON, allJSON []byte
	if len(vidBatch) > 0 {
		vidJSON, _ = json.Marshal(vidBatch)
	}
	if len(allBatch) > 0 {
		allJSON, _ = json.Marshal(allBatch)
	}

	for _, c := range clients {
		payload := vidJSON
		if c.includeAll {
			payload = allJSON
		}
		if len(payload) == 0 {
			continue
		}
		select {
		case c.ch <- sseEvent{Name: "packets", Data: payload}:
		default:
		}
	}
}

func (s *Server) broadcastSnapshots() {
	s.mu.Lock()
	if len(s.clients) == 0 {
		s.mu.Unlock()
		return
	}
	var needVid, needAll bool
	clients := make([]*sseClient, 0, len(s.clients))
	for _, c := range s.clients {
		clients = append(clients, c)
		if c.includeAll {
			needAll = true
		} else {
			needVid = true
		}
	}
	s.mu.Unlock()

	var vidSnap, allSnap []byte
	if needVid {
		vidSnap, _ = json.Marshal(s.buildSnapshot(false))
	}
	if needAll {
		allSnap, _ = json.Marshal(s.buildSnapshot(true))
	}

	for _, c := range clients {
		data := vidSnap
		if c.includeAll {
			data = allSnap
		}
		if len(data) == 0 {
			continue
		}
		select {
		case c.ch <- sseEvent{Name: "snapshot", Data: data}:
		default:
		}
	}
}

func (s *Server) spaHandler() http.Handler {
	if s.staticFS == nil {
		return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			w.Header().Set("Content-Type", "text/plain; charset=utf-8")
			w.WriteHeader(http.StatusOK)
			_, _ = w.Write([]byte("ESB Video Transmitter Monitor API is running. Build the Angular SPA in web/ to serve the UI.\n"))
		})
	}
	fileServer := http.FileServer(http.FS(s.staticFS))
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		clean := strings.TrimPrefix(path.Clean(r.URL.Path), "/")
		if clean == "" {
			clean = "index.html"
		}
		if f, err := s.staticFS.Open(clean); err == nil {
			_ = f.Close()
			fileServer.ServeHTTP(w, r)
			return
		}
		indexData, err := fs.ReadFile(s.staticFS, "index.html")
		if err != nil {
			http.NotFound(w, r)
			return
		}
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		w.WriteHeader(http.StatusOK)
		_, _ = w.Write(indexData)
	})
}

func writeSSE(w http.ResponseWriter, flusher http.Flusher, event string, data []byte) {
	_, _ = fmt.Fprintf(w, "event: %s\ndata: %s\n\n", event, data)
	flusher.Flush()
}

func writeJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(v)
}

func parseBoolQuery(r *http.Request, key string) bool {
	v := strings.ToLower(strings.TrimSpace(r.URL.Query().Get(key)))
	return v == "1" || v == "true" || v == "yes"
}

func withCORS(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Access-Control-Allow-Origin", "*")
		w.Header().Set("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
		w.Header().Set("Access-Control-Allow-Headers", "Content-Type")
		if r.Method == http.MethodOptions {
			w.WriteHeader(http.StatusNoContent)
			return
		}
		next.ServeHTTP(w, r)
	})
}
