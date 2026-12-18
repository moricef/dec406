package engine

import (
	"bufio"
	"encoding/json"
	"fmt"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/moricef/dec406/dec406-web/sqlitefile"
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

// OpenStore opens an SQLite file for the tests, as the standalone program does.
func OpenStore(path string, b *Broker) (*Store, error) {
	db, err := sqlitefile.Open(path)
	if err != nil {
		return nil, err
	}
	s, err := NewStore(db, b)
	if err != nil {
		db.Close()
		return nil, err
	}
	return s, nil
}

func testRoutes(s *Store, b *Broker) http.Handler {
	mux := http.NewServeMux()
	NewAPI(s, b).Mount(mux, "/api/v1")
	return mux
}

func fixture(t *testing.T) [][]byte {
	t.Helper()
	f, err := os.Open("../testdata/events.jsonl")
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
	h := testRoutes(s, b)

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
	// session 028c...: sequences 1, 2, 5 -> 3 and 4 missing; session 025b...
	// has a single event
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
	srv := httptest.NewServer(testRoutes(s, b))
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
	if _, err := ListenUDP(addr, s); err != nil {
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

// event returns a fixture line with some fields replaced.
func event(t *testing.T, idx int, set map[string]any) []byte {
	t.Helper()
	var m map[string]any
	if err := json.Unmarshal(fixture(t)[idx], &m); err != nil {
		t.Fatal(err)
	}
	for k, v := range set {
		m[k] = v
	}
	b, _ := json.Marshal(m)
	return b
}

func TestStationsWhileIngesting(t *testing.T) {
	s, b := newTestStore(t)
	h := testRoutes(s, b)
	done := make(chan struct{})
	go func() {
		defer close(done)
		for i := 1; i <= 300; i++ {
			s.Ingest(event(t, 0, map[string]any{"session_id": "load", "sequence": i}))
		}
	}()
	for i := 0; i < 50; i++ {
		ok := make(chan struct{})
		go func() {
			rec := httptest.NewRecorder()
			h.ServeHTTP(rec, httptest.NewRequest("GET", "/api/v1/stations", nil))
			close(ok)
		}()
		select {
		case <-ok:
		case <-time.After(3 * time.Second):
			t.Fatal("/api/v1/stations blocked while events were being stored")
		}
	}
	select {
	case <-done:
	case <-time.After(10 * time.Second):
		t.Fatal("ingestion blocked")
	}
}

func TestLateEventsAndRestart(t *testing.T) {
	path := filepath.Join(t.TempDir(), "t.db")
	missing := func(s *Store) int64 {
		m, err := s.MissingSequences()
		if err != nil {
			t.Fatal(err)
		}
		return m["(unnamed)"]
	}
	s, _ := OpenStore(path, nil)
	for _, q := range []int{1, 2, 5} {
		s.Ingest(event(t, 0, map[string]any{"session_id": "late", "sequence": q}))
	}
	if n := missing(s); n != 2 {
		t.Fatalf("missing before late events: %d", n)
	}
	s.Close()
	s, _ = OpenStore(path, nil)
	defer s.Close()
	if n := missing(s); n != 2 {
		t.Fatalf("missing after restart: %d", n)
	}
	for _, q := range []int{3, 4} {
		s.Ingest(event(t, 0, map[string]any{"session_id": "late", "sequence": q}))
	}
	if n := missing(s); n != 0 {
		t.Fatalf("missing after late events: %d", n)
	}
}

func TestOutOfOrderKeepsLatestValues(t *testing.T) {
	s, b := newTestStore(t)
	h := testRoutes(s, b)
	// the newer frame and status arrive first, older ones afterwards
	s.Ingest(event(t, 2, map[string]any{"session_id": "o", "sequence": 9,
		"received_at": "2026-12-18T12:00:09.000Z", "snr_db": 30.0}))
	s.Ingest(event(t, 0, map[string]any{"session_id": "o", "sequence": 10,
		"time": "2026-12-18T12:00:10.000Z", "uptime_s": 999}))
	s.Ingest(event(t, 2, map[string]any{"session_id": "o", "sequence": 1,
		"received_at": "2026-12-18T12:00:01.000Z", "snr_db": 5.0}))
	s.Ingest(event(t, 0, map[string]any{"session_id": "o", "sequence": 2,
		"time": "2026-12-18T12:00:02.000Z", "uptime_s": 1}))

	var beacons []beacon
	getJSON(t, h, "/api/v1/beacons", &beacons)
	if len(beacons) != 1 || beacons[0].LastSnr == nil || *beacons[0].LastSnr != 30.0 ||
		*beacons[0].LastSeen != "2026-12-18T12:00:09.000Z" {
		t.Fatalf("beacon latest values: %+v", beacons)
	}
	var stations []station
	getJSON(t, h, "/api/v1/stations", &stations)
	var st map[string]any
	json.Unmarshal(stations[0].LastStatus, &st)
	if st["uptime_s"].(float64) != 999 {
		t.Fatalf("latest status: %v", st)
	}
}

func TestMemoryDatabase(t *testing.T) {
	s, err := OpenStore(":memory:", nil)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	h := testRoutes(s, nil)
	done := make(chan struct{})
	go func() {
		defer close(done)
		for i := 1; i <= 100; i++ {
			if _, err := s.Ingest(event(t, 0, map[string]any{"session_id": "m", "sequence": i})); err != nil {
				t.Error(err)
				return
			}
		}
	}()
	for i := 0; i < 20; i++ {
		var st []station
		getJSON(t, h, "/api/v1/stations", &st)
	}
	<-done
	var st []station
	getJSON(t, h, "/api/v1/stations", &st)
	if len(st) != 1 || st[0].MissingSeq != 0 {
		t.Fatalf("in-memory stations: %+v", st)
	}
}

func TestOversizeLineDoesNotStopInput(t *testing.T) {
	s, _ := newTestStore(t)
	big := event(t, 0, map[string]any{"session_id": "big", "sequence": 1,
		"filler": strings.Repeat("x", 2_000_000)})
	ok := event(t, 0, map[string]any{"session_id": "after", "sequence": 1})
	in := strings.NewReader(string(big) + "\n" + string(ok) + "\n")
	ReadLines(in, s, "test")
	var n int
	s.db.QueryRow(`SELECT COUNT(*) FROM events WHERE session = 'after'`).Scan(&n)
	if n != 1 {
		t.Fatalf("event after an oversize line: %d stored", n)
	}
}

func TestOutOfRangePositionNotServed(t *testing.T) {
	s, b := newTestStore(t)
	s.Ingest(event(t, 2, map[string]any{"session_id": "p", "sequence": 1,
		"hex_id": "BADPOS", "position": map[string]any{"lat": 999, "lon": -500}}))
	var beacons []beacon
	getJSON(t, testRoutes(s, b), "/api/v1/beacons", &beacons)
	if len(beacons) != 1 || beacons[0].Lat != nil || beacons[0].Lon != nil {
		t.Fatalf("out-of-range position served: %+v", beacons)
	}
}

func TestEventFilterSeveralKinds(t *testing.T) {
	s, b := newTestStore(t)
	for _, l := range fixture(t) {
		s.Ingest(l)
	}
	var ev []map[string]any
	getJSON(t, testRoutes(s, b), "/api/v1/events?event=frame,rejected", &ev)
	if len(ev) != 3 {
		t.Fatalf("frame,rejected: %d events", len(ev))
	}
}

func TestBeaconDetail(t *testing.T) {
	s, b := newTestStore(t)
	for _, l := range fixture(t) {
		s.Ingest(l)
	}
	s.Ingest(event(t, 2, map[string]any{"session_id": "d", "sequence": 1,
		"received_at": "2026-12-18T12:00:00.000Z", "snr_db": 3.0}))
	h := testRoutes(s, b)
	var d beaconDetail
	getJSON(t, h, "/api/v1/beacons/9C97FFFE1A8F00000000000", &d)
	if len(d.Receptions) != 2 || d.Receptions[0].SnrDb == nil || *d.Receptions[0].SnrDb == 3.0 {
		t.Fatalf("receptions newest first: %+v", d.Receptions)
	}
	var latest map[string]any
	json.Unmarshal(d.Latest, &latest)
	if latest["tac"].(float64) != 65535 || latest["received_at"] == "2026-12-18T12:00:00.000Z" {
		t.Fatalf("latest frame: %v", latest)
	}
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest("GET", "/api/v1/beacons/NOPE", nil))
	if rec.Code != 404 {
		t.Fatalf("unknown beacon: %d", rec.Code)
	}
}

func TestAlertEventsShowMailStatus(t *testing.T) {
	s, b := newTestStore(t)
	for _, l := range fixture(t) {
		s.Ingest(l)
	}
	hex := "9C97FFFE1A8F00000000000"
	for i, st := range []string{"sending", "failed"} {
		line, _ := json.Marshal(map[string]any{"schema_version": 1, "event": "alert",
			"station_id": "t", "session_id": "m", "sequence": i + 1,
			"time": fmt.Sprintf("2030-01-01T00:00:0%d.000Z", i), "alert_id": 1,
			"generation": "SGB", "hex_id": hex, "status": st, "test_mode": true, "exit_code": 1})
		if _, err := s.Ingest(line); err != nil {
			t.Fatal(err)
		}
	}
	h := testRoutes(s, b)
	var bs []beacon
	getJSON(t, h, "/api/v1/beacons", &bs)
	found := false
	for _, x := range bs {
		if x.HexID == hex {
			found = true
			if x.MailStatus == nil || *x.MailStatus != "failed" || x.MailTest == nil || !*x.MailTest {
				t.Fatalf("mail status: %+v", x)
			}
		}
	}
	var d beaconDetail
	getJSON(t, h, "/api/v1/beacons/"+hex, &d)
	if !found || len(d.Mails) != 2 {
		t.Fatalf("found %v, mails %d", found, len(d.Mails))
	}
}

// Close is for the tests only: the host owns the database it gave NewStore.
func (s *Store) Close() error { return s.db.Close() }

func TestMountBesideRootHandler(t *testing.T) {
	s, b := newTestStore(t)
	mux := http.NewServeMux()
	NewAPI(s, b).Mount(mux, "/api/v1")
	mux.Handle("GET /", http.NotFoundHandler()) // panics on a pattern conflict
	var bs []beacon
	getJSON(t, mux, "/api/v1/beacons", &bs)
}
