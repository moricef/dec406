package main

import (
	"bufio"
	"encoding/json"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func newTestStore(t *testing.T) (*Store, *Broker) {
	t.Helper()
	b := NewBroker()
	s, err := OpenStore(filepath.Join(t.TempDir(), "t.db"), b)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { s.Close() })
	return s, b
}

func fixture(t *testing.T) [][]byte {
	t.Helper()
	f, err := os.Open("testdata/events.jsonl")
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	var out [][]byte
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		out = append(out, append([]byte(nil), sc.Bytes()...))
	}
	return out
}

func getJSON(t *testing.T, h http.Handler, url string, v any) {
	t.Helper()
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest("GET", url, nil))
	if rec.Code != 200 {
		t.Fatalf("%s: status %d %s", url, rec.Code, rec.Body)
	}
	if err := json.Unmarshal(rec.Body.Bytes(), v); err != nil {
		t.Fatalf("%s: %v", url, err)
	}
}

func TestIngestAndAPI(t *testing.T) {
	s, b := newTestStore(t)
	for _, l := range fixture(t) {
		if _, err := s.Ingest(l); err != nil {
			t.Fatal(err)
		}
	}
	// a line read twice (e.g. a file followed again) is stored once
	if e, err := s.Ingest(fixture(t)[1]); err != nil || e != nil {
		t.Fatalf("duplicate: %v %v", e, err)
	}
	h := (&API{store: s, broker: b}).Routes()

	var events []map[string]any
	getJSON(t, h, "/api/v1/events", &events)
	if len(events) != 4 || events[0]["id"].(float64) != 4 {
		t.Fatalf("events: %d, newest id %v", len(events), events[0]["id"])
	}
	getJSON(t, h, "/api/v1/events?event=frame&limit=1", &events)
	if len(events) != 1 || events[0]["generation"] != "SGB" {
		t.Fatalf("filtered events: %v", events)
	}

	var beacons []beacon
	getJSON(t, h, "/api/v1/beacons", &beacons)
	if len(beacons) != 2 {
		t.Fatalf("beacons: %d", len(beacons))
	}
	var sgb *beacon
	for i := range beacons {
		if beacons[i].HexID == "9C97FFFE1A8F00000000000" {
			sgb = &beacons[i]
		}
	}
	if sgb == nil || sgb.Lat == nil || *sgb.Lat < 43.5 || sgb.AlertExclusion == nil ||
		*sgb.AlertExclusion != "self-test" {
		t.Fatalf("SGB beacon: %+v", sgb)
	}

	var stations []station
	getJSON(t, h, "/api/v1/stations", &stations)
	if len(stations) != 1 || stations[0].Frames != 2 || stations[0].Rejected != 1 {
		t.Fatalf("stations: %+v", stations)
	}
	// session 028c...: sequences 1, 2, 5 -> 3 and 4 missing
	if stations[0].MissingSeq != 2 {
		t.Fatalf("missing sequences: %d", stations[0].MissingSeq)
	}
	if string(stations[0].LastStatus) == "null" {
		t.Fatal("no last status")
	}
}

func TestRejectsBadLines(t *testing.T) {
	s, _ := newTestStore(t)
	for _, l := range []string{
		`not json`,
		`{"schema_version":2,"event":"frame","session_id":"a","sequence":1}`,
		`{"schema_version":1,"event":"other","session_id":"a","sequence":1}`,
		`{"schema_version":1,"event":"frame","session_id":"","sequence":1}`,
	} {
		if _, err := s.Ingest([]byte(l)); err == nil {
			t.Errorf("accepted %q", l)
		}
	}
}

func TestStreamAndUDP(t *testing.T) {
	s, b := newTestStore(t)
	srv := httptest.NewServer((&API{store: s, broker: b}).Routes())
	defer srv.Close()
	resp, err := http.Get(srv.URL + "/api/v1/stream")
	if err != nil {
		t.Fatal(err)
	}
	defer resp.Body.Close()
	rd := bufio.NewReader(resp.Body)
	if l, _ := rd.ReadString('\n'); !strings.HasPrefix(l, ":") {
		t.Fatalf("stream opening: %q", l)
	}

	pc, err := net.ListenPacket("udp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	addr := pc.LocalAddr().String()
	pc.Close()
	if err := listenUDP(addr, s); err != nil {
		t.Fatal(err)
	}
	conn, err := net.Dial("udp", addr)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	line := fixture(t)[2]
	conn.Write(append(line, '\n'))

	got := make(chan string, 1)
	go func() {
		for {
			l, err := rd.ReadString('\n')
			if err != nil {
				return
			}
			if strings.HasPrefix(l, "data: ") {
				got <- l
				return
			}
		}
	}()
	select {
	case l := <-got:
		if !strings.Contains(l, `"hex_id":"9C97FFFE1A8F00000000000"`) || !strings.Contains(l, `"id":1`) {
			t.Fatalf("stream event: %s", l)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("no event on the stream after a UDP datagram")
	}
}
