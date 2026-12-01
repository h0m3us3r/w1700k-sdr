package main

import (
	"context"
	"embed"
	"encoding/json"
	"errors"
	"flag"
	"io/fs"
	"log"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"syscall"
	"time"

	"esb-monitor/internal/classifier"
	"esb-monitor/internal/pcap"
	"esb-monitor/internal/server"
)

//go:embed all:static
var embeddedStatic embed.FS

func writeStatusAtomic(path string, st server.UnitStatus) {
	if path == "" {
		return
	}
	data, err := json.Marshal(st)
	if err != nil {
		return
	}
	data = append(data, '\n')
	dir := filepath.Dir(path)
	_ = os.MkdirAll(dir, 0o755)
	tmp := path + ".tmp"
	if err := os.WriteFile(tmp, data, 0o644); err != nil {
		return
	}
	_ = os.Rename(tmp, path)
}

func main() {
	sourceAddr := flag.String("source", "10.77.0.1:57014", "TCP host:port or unix:///path.sock of the 2.4 GHz ESB PCAP packet stream")
	listenAddr := flag.String("listen", ":8080", "HTTP listen address for the API and Angular SPA")
	pcapFile := flag.String("pcap-file", "", "Optional local PCAP file to replay instead of connecting to -source")
	webDir := flag.String("web-dir", "", "Optional directory to serve SPA assets from disk instead of embedded build")
	statusFile := flag.String("status-file", "", "Optional JSON status file path updated every second for control hub integration")
	minPayload := flag.Int("min-payload", 24, "Minimum payload bytes considered large/video-like for filtering")
	minPackets := flag.Int("min-packets", 5, "Minimum packets required before classifying a device")
	minConfidence := flag.Int("min-confidence", 50, "Minimum heuristic confidence score (0-100) for video TX classification")
	flag.Parse()

	cfg := classifier.Config{
		MinPackets:    *minPackets,
		MinPayloadLen: *minPayload,
		MinConfidence: *minConfidence,
	}
	tracker := classifier.NewTracker(cfg)

	var staticFS fs.FS
	if *webDir != "" {
		staticFS = os.DirFS(*webDir)
		log.Printf("[http] serving SPA assets from disk: %s", *webDir)
	} else if sub, err := fs.Sub(embeddedStatic, "static"); err == nil {
		if _, err := fs.Stat(sub, "index.html"); err == nil {
			staticFS = sub
			log.Printf("[http] serving embedded Angular SPA")
		}
	}

	var srv *server.Server
	runner := server.NewStreamRunner(*sourceAddr, *pcapFile, func(pkt *pcap.Packet) {
		srv.HandlePacket(pkt)
	})
	srv = server.New(tracker, runner, staticFS)

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	srv.StartBroadcasters(ctx)
	go runner.Run(ctx)

	if *statusFile != "" {
		writeStatusAtomic(*statusFile, srv.UnitStatus())
		go func() {
			t := time.NewTicker(1 * time.Second)
			defer t.Stop()
			for {
				select {
				case <-ctx.Done():
					return
				case <-t.C:
					writeStatusAtomic(*statusFile, srv.UnitStatus())
				}
			}
		}()
	}

	httpServer := &http.Server{
		Addr:              *listenAddr,
		Handler:           srv.Handler(),
		ReadHeaderTimeout: 10 * time.Second,
	}

	go func() {
		displayListen := *listenAddr
		if len(displayListen) > 0 && displayListen[0] == ':' {
			displayListen = "localhost" + displayListen
		}
		log.Printf("[http] listening on http://%s (source=%s)", displayListen, *sourceAddr)
		if err := httpServer.ListenAndServe(); err != nil && !errors.Is(err, http.ErrServerClosed) {
			log.Fatalf("[http] listen failed: %v", err)
		}
	}()

	<-ctx.Done()
	log.Printf("[main] shutting down...")
	if *statusFile != "" {
		_ = os.Remove(*statusFile)
	}
	shutdownCtx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	_ = httpServer.Shutdown(shutdownCtx)
}
