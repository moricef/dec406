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
	"context"
	"errors"
	"flag"
	"log"
	"net/http"
	"os"
	"os/signal"
	"syscall"
	"time"

	"github.com/moricef/dec406/dec406-web/engine"
	"github.com/moricef/dec406/dec406-web/sqlitefile"
)

func main() {
	httpAddr := flag.String("http", "127.0.0.1:8406", "HTTP listen address")
	udpAddr := flag.String("udp", "", "receive events over UDP, e.g. 127.0.0.1:4060")
	stdin := flag.Bool("stdin", false, "read events from standard input")
	dbPath := flag.String("db", "dec406.db", "SQLite database file")
	flag.Parse()
	if *udpAddr == "" && !*stdin {
		log.Fatal("no event source: give -udp ADDR and/or -stdin")
	}

	db, err := sqlitefile.Open(*dbPath)
	if err != nil {
		log.Fatalf("database %s: %v", *dbPath, err)
	}
	defer db.Close()
	broker := engine.NewBroker()
	store, err := engine.NewStore(db, broker)
	if err != nil {
		log.Fatalf("database %s: %v", *dbPath, err)
	}

	if *udpAddr != "" {
		if _, err := engine.ListenUDP(*udpAddr, store); err != nil {
			log.Fatalf("udp %s: %v", *udpAddr, err)
		}
	}
	if *stdin {
		go engine.ReadLines(os.Stdin, store, "stdin")
	}

	mux := http.NewServeMux()
	engine.NewAPI(store, broker).Mount(mux, "/api/v1")
	mux.Handle("GET /", uiHandler())
	srv := &http.Server{Addr: *httpAddr, Handler: mux, ReadHeaderTimeout: 10 * time.Second}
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
