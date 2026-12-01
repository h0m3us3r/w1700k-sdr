package server

import (
	"context"
	"errors"
	"io"
	"log"
	"net"
	"os"
	"strings"
	"sync"
	"time"

	"esb-monitor/internal/pcap"
)

// SourceStatus describes the current state of the upstream packet feed.
type SourceStatus struct {
	Address     string    `json:"address"`
	Mode        string    `json:"mode"` // "tcp", "unix", or "pcap_file"
	Connected   bool      `json:"connected"`
	LastError   string    `json:"last_error,omitempty"`
	ConnectedAt time.Time `json:"connected_at,omitempty"`
	Reconnects  int       `json:"reconnects"`
	LinkType    uint32    `json:"link_type,omitempty"`
}

// StreamRunner maintains a resilient connection to the upstream PCAP stream (TCP, Unix socket, or file)
// and invokes onPacket for each parsed ESB packet.
type StreamRunner struct {
	sourceAddr string
	network    string
	dialAddr   string
	pcapFile   string
	onPacket   func(*pcap.Packet)

	mu     sync.RWMutex
	status SourceStatus
}

// NewStreamRunner creates a new StreamRunner for a TCP address, unix:///path socket, or local PCAP file.
func NewStreamRunner(sourceAddr, pcapFile string, onPacket func(*pcap.Packet)) *StreamRunner {
	mode := "tcp"
	network := "tcp"
	dialAddr := sourceAddr
	display := sourceAddr
	if pcapFile != "" {
		mode = "pcap_file"
		network = ""
		dialAddr = ""
		display = pcapFile
	} else if strings.HasPrefix(sourceAddr, "unix://") {
		mode = "unix"
		network = "unix"
		dialAddr = strings.TrimPrefix(sourceAddr, "unix://")
	} else if strings.HasPrefix(sourceAddr, "unix:") {
		mode = "unix"
		network = "unix"
		dialAddr = strings.TrimPrefix(sourceAddr, "unix:")
	}
	return &StreamRunner{
		sourceAddr: sourceAddr,
		network:    network,
		dialAddr:   dialAddr,
		pcapFile:   pcapFile,
		onPacket:   onPacket,
		status: SourceStatus{
			Address: display,
			Mode:    mode,
		},
	}
}

// Status returns a snapshot of the upstream connection state.
func (s *StreamRunner) Status() SourceStatus {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return s.status
}

// Run blocks until ctx is canceled, reconnecting with exponential backoff on TCP errors.
func (s *StreamRunner) Run(ctx context.Context) {
	if s.pcapFile != "" {
		s.runFileLoop(ctx)
		return
	}
	s.runTCPLoop(ctx)
}

func (s *StreamRunner) runTCPLoop(ctx context.Context) {
	backoff := 500 * time.Millisecond
	const maxBackoff = 10 * time.Second

	for {
		if ctx.Err() != nil {
			return
		}

		dialer := net.Dialer{Timeout: 5 * time.Second}
		if s.network == "tcp" {
			dialer.KeepAlive = 15 * time.Second
		}
		conn, err := dialer.DialContext(ctx, s.network, s.dialAddr)
		if err != nil {
			if ctx.Err() != nil {
				return
			}
			s.setDisconnected(err.Error(), true)
			log.Printf("[source] dial %s failed: %v (retrying in %v)", s.sourceAddr, err, backoff)
			select {
			case <-ctx.Done():
				return
			case <-time.After(backoff):
			}
			backoff *= 2
			if backoff > maxBackoff {
				backoff = maxBackoff
			}
			continue
		}

		backoff = 500 * time.Millisecond
		done := make(chan struct{})
		go func() {
			select {
			case <-ctx.Done():
				_ = conn.Close()
			case <-done:
			}
		}()

		err = s.consumeStream(ctx, conn)
		close(done)
		_ = conn.Close()

		if ctx.Err() != nil {
			return
		}
		errMsg := "upstream closed connection"
		if err != nil && !errors.Is(err, io.EOF) {
			errMsg = err.Error()
		}
		s.setDisconnected(errMsg, true)
		log.Printf("[source] stream from %s ended: %s (reconnecting in 1s)", s.sourceAddr, errMsg)
		select {
		case <-ctx.Done():
			return
		case <-time.After(1 * time.Second):
		}
	}
}

func (s *StreamRunner) runFileLoop(ctx context.Context) {
	for {
		if ctx.Err() != nil {
			return
		}
		f, err := os.Open(s.pcapFile)
		if err != nil {
			s.setDisconnected(err.Error(), false)
			log.Printf("[source] open pcap file %s failed: %v", s.pcapFile, err)
			return
		}
		err = s.consumeFileWithPacing(ctx, f)
		_ = f.Close()
		if ctx.Err() != nil {
			return
		}
		if err != nil && !errors.Is(err, io.EOF) {
			s.setDisconnected(err.Error(), false)
			log.Printf("[source] pcap replay error: %v", err)
			return
		}
		// Loop replay cleanly after brief pause
		select {
		case <-ctx.Done():
			return
		case <-time.After(500 * time.Millisecond):
		}
	}
}

func (s *StreamRunner) consumeStream(ctx context.Context, r io.Reader) error {
	reader, err := pcap.NewReader(r)
	if err != nil {
		return err
	}
	hdr := reader.Header()
	s.setConnected(hdr.LinkType)
	log.Printf("[source] connected to %s (PCAP v%d.%d, linktype=%d)", s.sourceAddr, hdr.VersionMajor, hdr.VersionMinor, hdr.LinkType)

	for {
		if ctx.Err() != nil {
			return ctx.Err()
		}
		pkt, err := reader.Next()
		if err != nil {
			return err
		}
		s.onPacket(pkt)
	}
}

func (s *StreamRunner) consumeFileWithPacing(ctx context.Context, r io.Reader) error {
	reader, err := pcap.NewReader(r)
	if err != nil {
		return err
	}
	hdr := reader.Header()
	s.setConnected(hdr.LinkType)

	var lastTS float64
	for {
		if ctx.Err() != nil {
			return ctx.Err()
		}
		pkt, err := reader.Next()
		if err != nil {
			return err
		}
		if lastTS > 0 && pkt.Timestamp > lastTS {
			delta := time.Duration((pkt.Timestamp - lastTS) * float64(time.Second))
			if delta > 0 && delta < 250*time.Millisecond {
				select {
				case <-ctx.Done():
					return ctx.Err()
				case <-time.After(delta):
				}
			}
		}
		lastTS = pkt.Timestamp
		pkt.ReceivedAt = time.Now().UTC()
		s.onPacket(pkt)
	}
}

func (s *StreamRunner) setConnected(linkType uint32) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.status.Connected = true
	s.status.LastError = ""
	s.status.ConnectedAt = time.Now().UTC()
	s.status.LinkType = linkType
}

func (s *StreamRunner) setDisconnected(errMsg string, countReconnect bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.status.Connected = false
	s.status.LastError = errMsg
	if countReconnect {
		s.status.Reconnects++
	}
}
