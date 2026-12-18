// dec406-web collects the JSON Lines events of one or more dec406_scan
// stations, keeps them in SQLite and serves them over HTTP.
//
//	dec406_scan 406.0M 406.1M --json udp://127.0.0.1:4060 &
//	dec406-web -udp 127.0.0.1:4060
//	ssh firmin tail -F dec406_events.jsonl | dec406-web -stdin
//
// API: /api/v1/events, /api/v1/beacons, /api/v1/stations, /api/v1/stream (SSE).
package main

import (
	"bufio"
	"bytes"
	"context"
	"errors"
	"flag"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"os/signal"
	"syscall"
	"time"
)

const maxLine = 64 * 1024 // dec406 events are a few kB at most

// readLines ingests one event per line. A line longer than maxLine is
// skipped up to its newline instead of stopping the input.
func readLines(r io.Reader, store *Store, source string) {
	br := bufio.NewReaderSize(r, maxLine)
	for {
		line, err := br.ReadSlice('\n')
		if errors.Is(err, bufio.ErrBufferFull) {
			for errors.Is(err, bufio.ErrBufferFull) {
				_, err = br.ReadSlice('\n')
			}
			log.Printf("%s: line longer than %d bytes ignored", source, maxLine)
			if err != nil && !errors.Is(err, bufio.ErrBufferFull) {
				break
			}
			continue
		}
		line = bytes.TrimRight(line, "\r\n")
		if len(line) > 0 {
			if _, ierr := store.Ingest(line); ierr != nil {
				log.Printf("%s: line ignored: %v", source, ierr)
			}
		}
		if err != nil {
			if !errors.Is(err, io.EOF) {
				log.Printf("%s: %v", source, err)
			}
			break
		}
	}
	log.Printf("%s: end of input, no more events from it", source)
}

func listenUDP(addr string, store *Store) error {
	pc, err := net.ListenPacket("udp", addr)
	if err != nil {
		return err
	}
	log.Printf("listening for events on udp %s", pc.LocalAddr())
	go func() {
		buf := make([]byte, 65535)
		for {
			n, from, err := pc.ReadFrom(buf)
			if err != nil {
				if errors.Is(err, net.ErrClosed) {
					return
				}
				log.Printf("udp: %v", err)
				continue
			}
			// one event per datagram, normally ending with a newline
			line := buf[:n]
			if n > 0 && line[n-1] == '\n' {
				line = line[:n-1]
			}
			if _, err := store.Ingest(line); err != nil {
				log.Printf("udp %s: datagram ignored: %v", from, err)
			}
		}
	}()
	return nil
}

func main() {
	httpAddr := flag.String("http", "127.0.0.1:8406", "HTTP listen address")
	udpAddr := flag.String("udp", "", "receive events over UDP, e.g. 127.0.0.1:4060")
	stdin := flag.Bool("stdin", false, "read events from standard input")
	dbPath := flag.String("db", "dec406.db", "SQLite database file")
	flag.Parse()
	if *udpAddr == "" && !*stdin {
		log.Fatal("no event source: give -udp ADDR and/or -stdin")
	}

	broker := NewBroker()
	store, err := OpenStore(*dbPath, broker)
	if err != nil {
		log.Fatalf("database %s: %v", *dbPath, err)
	}
	defer store.Close()

	if *udpAddr != "" {
		if err := listenUDP(*udpAddr, store); err != nil {
			log.Fatalf("udp %s: %v", *udpAddr, err)
		}
	}
	if *stdin {
		go readLines(os.Stdin, store, "stdin")
	}

	api := &API{store: store, broker: broker}
	srv := &http.Server{Addr: *httpAddr, Handler: api.Routes(), ReadHeaderTimeout: 10 * time.Second}
	go func() {
		log.Printf("serving http://%s/api/v1/", *httpAddr)
		if err := srv.ListenAndServe(); err != nil && !errors.Is(err, http.ErrServerClosed) {
			log.Fatalf("http %s: %v", *httpAddr, err)
		}
	}()

	sig := make(chan os.Signal, 1)
	signal.Notify(sig, os.Interrupt, syscall.SIGTERM)
	<-sig
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	srv.Shutdown(ctx)
	log.Print("stopped")
}
