package engine

import (
	"database/sql"
	"encoding/json"
	"errors"
	"fmt"
	"net/http"
	"strconv"
	"strings"
	"sync"
	"time"
)

// Broker fans new events out to the live (Server-Sent Events) clients. A
// client that does not keep up loses events rather than slowing ingestion.
type Broker struct {
	mu      sync.Mutex
	clients map[chan []byte]struct{}
}

func NewBroker() *Broker { return &Broker{clients: map[chan []byte]struct{}{}} }

func (b *Broker) Subscribe() chan []byte {
	ch := make(chan []byte, 64)
	b.mu.Lock()
	b.clients[ch] = struct{}{}
	b.mu.Unlock()
	return ch
}

func (b *Broker) Unsubscribe(ch chan []byte) {
	b.mu.Lock()
	delete(b.clients, ch)
	b.mu.Unlock()
}

func (b *Broker) Publish(ev []byte) {
	b.mu.Lock()
	defer b.mu.Unlock()
	for ch := range b.clients {
		select {
		case ch <- ev:
		default:
		}
	}
}

type API struct {
	store  *Store
	broker *Broker
}

func NewAPI(store *Store, broker *Broker) *API { return &API{store: store, broker: broker} }

// Mount serves the API under prefix (for example "/api/v1"):
// prefix+"/events", "/beacons", "/beacons/{hex}", "/stations", "/stream".
// It registers "GET prefix/", so the host may also serve "GET /".
func (a *API) Mount(mux *http.ServeMux, prefix string) {
	m := http.NewServeMux()
	m.HandleFunc("GET /events", a.events)
	m.HandleFunc("GET /beacons", a.beacons)
	m.HandleFunc("GET /beacons/{hex}", a.beacon)
	m.HandleFunc("GET /stations", a.stations)
	m.HandleFunc("GET /stream", a.stream)
	mux.Handle("GET "+prefix+"/", http.StripPrefix(prefix, m))
}

func writeJSON(w http.ResponseWriter, v any) {
	w.Header().Set("Content-Type", "application/json")
	json.NewEncoder(w).Encode(v)
}

func intParam(r *http.Request, name string, def, max int64) int64 {
	v, err := strconv.ParseInt(r.URL.Query().Get(name), 10, 64)
	if err != nil || v < 1 {
		return def
	}
	if max > 0 && v > max {
		return max
	}
	return v
}

// GET /api/v1/events?limit=100&before_id=N&station=S&event=frame
// Newest first; each item is the event as dec406 wrote it, plus "id".
func (a *API) events(w http.ResponseWriter, r *http.Request) {
	q := `SELECT id, raw FROM events WHERE id < ?`
	args := []any{intParam(r, "before_id", 1<<62, 0)}
	if st := r.URL.Query().Get("station"); st != "" {
		q += ` AND station = ?`
		args = append(args, st)
	}
	// event=frame or event=frame,rejected
	if ev := r.URL.Query().Get("event"); ev != "" {
		kinds := strings.Split(ev, ",")
		q += ` AND event IN (?` + strings.Repeat(`,?`, len(kinds)-1) + `)`
		for _, k := range kinds {
			args = append(args, k)
		}
	}
	q += ` ORDER BY id DESC LIMIT ?`
	args = append(args, intParam(r, "limit", 100, 1000))
	rows, err := a.store.db.Query(q, args...)
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	defer rows.Close()
	out := []json.RawMessage{}
	for rows.Next() {
		var e Event
		var raw string
		if rows.Scan(&e.ID, &raw) == nil {
			e.Raw = json.RawMessage(raw)
			out = append(out, withID(&e))
		}
	}
	writeJSON(w, out)
}

type beacon struct {
	HexID          string   `json:"hex_id"`
	Generation     *string  `json:"generation"`
	CountryName    *string  `json:"country_name"`
	Frames         int64    `json:"frames"`
	Stations       int64    `json:"stations"`
	FirstSeen      *string  `json:"first_seen"`
	LastSeen       *string  `json:"last_seen"`
	LastFrequency  *float64 `json:"last_frequency_hz"`
	LastSnr        *float64 `json:"last_snr_db"`
	AlertExclusion *string  `json:"alert_exclusion"`
	Lat            *float64 `json:"lat"`
	Lon            *float64 `json:"lon"`
	MailStatus     *string  `json:"mail_status"`
	MailAt         *string  `json:"mail_at"`
	MailTest       *bool    `json:"mail_test"`
}

// GET /api/v1/beacons: one entry per Hex ID seen in a frame event, with the
// values of its latest frame by reception time (not arrival order).
func (a *API) beacons(w http.ResponseWriter, r *http.Request) {
	rows, err := a.store.db.Query(`
        WITH f AS (SELECT *, ROW_NUMBER() OVER (PARTITION BY hex_id
                                                ORDER BY ts DESC, id DESC) rn
                   FROM events WHERE event = 'frame' AND hex_id IS NOT NULL),
             g AS (SELECT hex_id, COUNT(*) n, COUNT(DISTINCT station) st,
                          MIN(ts) first, MAX(ts) last FROM f GROUP BY hex_id),
             m AS (SELECT hex_id, ts, json_extract(raw, '$.status') status,
                          json_extract(raw, '$.test_mode') test,
                          ROW_NUMBER() OVER (PARTITION BY hex_id ORDER BY ts DESC, id DESC) rn
                   FROM events WHERE event = 'alert' AND hex_id IS NOT NULL)
        SELECT f.hex_id, f.generation, f.country_name, g.n, g.st, g.first, g.last,
               f.frequency_hz, f.snr_db, f.alert_exclusion, f.lat, f.lon,
               m.status, m.ts, m.test
        FROM f JOIN g ON g.hex_id = f.hex_id
        LEFT JOIN m ON m.hex_id = f.hex_id AND m.rn = 1
        WHERE f.rn = 1
        ORDER BY g.last DESC`)
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	defer rows.Close()
	out := []beacon{}
	for rows.Next() {
		var b beacon
		if rows.Scan(&b.HexID, &b.Generation, &b.CountryName, &b.Frames, &b.Stations,
			&b.FirstSeen, &b.LastSeen, &b.LastFrequency, &b.LastSnr, &b.AlertExclusion,
			&b.Lat, &b.Lon, &b.MailStatus, &b.MailAt, &b.MailTest) == nil {
			out = append(out, b)
		}
	}
	writeJSON(w, out)
}

type reception struct {
	ID             int64    `json:"id"`
	Station        string   `json:"station_id"`
	ReceivedAt     *string  `json:"received_at"`
	FrequencyHz    *float64 `json:"frequency_hz"`
	SnrDb          *float64 `json:"snr_db"`
	AlertExclusion *string  `json:"alert_exclusion"`
}

type beaconDetail struct {
	HexID      string          `json:"hex_id"`
	Latest     json.RawMessage `json:"latest"`
	Receptions []reception     `json:"receptions"`
	// alert events of this beacon (sending, sent, failed), newest first
	Mails []json.RawMessage `json:"mails"`
}

// GET /api/v1/beacons/{hex}?limit=500: the latest frame of one beacon, as
// dec406 wrote it, and its receptions, newest first.
func (a *API) beacon(w http.ResponseWriter, r *http.Request) {
	hex := r.PathValue("hex")
	d := beaconDetail{HexID: hex, Receptions: []reception{}, Mails: []json.RawMessage{}}
	var raw string
	err := a.store.db.QueryRow(`SELECT raw FROM events WHERE event = 'frame' AND hex_id = ?
        ORDER BY ts DESC, id DESC LIMIT 1`, hex).Scan(&raw)
	if errors.Is(err, sql.ErrNoRows) {
		http.Error(w, "unknown beacon", http.StatusNotFound)
		return
	}
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	d.Latest = json.RawMessage(raw)
	rows, err := a.store.db.Query(`SELECT id, station, ts, frequency_hz, snr_db, alert_exclusion
        FROM events WHERE event = 'frame' AND hex_id = ? ORDER BY ts DESC, id DESC LIMIT ?`,
		hex, intParam(r, "limit", 500, 5000))
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	defer rows.Close()
	for rows.Next() {
		var x reception
		if rows.Scan(&x.ID, &x.Station, &x.ReceivedAt, &x.FrequencyHz, &x.SnrDb, &x.AlertExclusion) == nil {
			d.Receptions = append(d.Receptions, x)
		}
	}
	mrows, err := a.store.db.Query(`SELECT raw FROM events WHERE event = 'alert' AND hex_id = ?
        ORDER BY ts DESC, id DESC LIMIT 100`, hex)
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	defer mrows.Close()
	for mrows.Next() {
		var raw string
		if mrows.Scan(&raw) == nil {
			d.Mails = append(d.Mails, json.RawMessage(raw))
		}
	}
	writeJSON(w, d)
}

type station struct {
	StationID   string          `json:"station_id"`
	Frames      int64           `json:"frames"`
	Rejected    int64           `json:"rejected"`
	Errors      int64           `json:"errors"`
	MissingSeq  int64           `json:"missing_sequences"`
	LastEventAt *string         `json:"last_event_at"`
	LastStatus  json.RawMessage `json:"last_status"`
}

// GET /api/v1/stations: counters per station, its latest status event (by
// its own time, not arrival order) and how many events never arrived.
func (a *API) stations(w http.ResponseWriter, r *http.Request) {
	missing, err := a.store.MissingSequences()
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	rows, err := a.store.db.Query(`
        SELECT station,
               SUM(event = 'frame'), SUM(event = 'rejected'), SUM(event = 'error'),
               MAX(ts),
               (SELECT raw FROM events s WHERE s.station = e.station AND s.event = 'status'
                ORDER BY s.ts DESC, s.id DESC LIMIT 1)
        FROM events e GROUP BY station ORDER BY station`)
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	defer rows.Close()
	out := []station{}
	for rows.Next() {
		var s station
		var status sql.NullString
		if rows.Scan(&s.StationID, &s.Frames, &s.Rejected, &s.Errors, &s.LastEventAt, &status) == nil {
			if status.Valid {
				s.LastStatus = json.RawMessage(status.String)
			} else {
				s.LastStatus = json.RawMessage("null")
			}
			s.MissingSeq = missing[s.StationID]
			out = append(out, s)
		}
	}
	writeJSON(w, out)
}

// GET /api/v1/stream: Server-Sent Events, one "data:" line per new event.
func (a *API) stream(w http.ResponseWriter, r *http.Request) {
	flusher, ok := w.(http.Flusher)
	if !ok {
		http.Error(w, "streaming unsupported", http.StatusInternalServerError)
		return
	}
	w.Header().Set("Content-Type", "text/event-stream")
	w.Header().Set("Cache-Control", "no-cache")
	ch := a.broker.Subscribe()
	defer a.broker.Unsubscribe(ch)
	fmt.Fprint(w, ": dec406-web\n\n")
	flusher.Flush()
	tick := time.NewTicker(15 * time.Second)
	defer tick.Stop()
	for {
		select {
		case <-r.Context().Done():
			return
		case ev := <-ch:
			fmt.Fprintf(w, "data: %s\n\n", ev)
			flusher.Flush()
		case <-tick.C:
			fmt.Fprint(w, ": keepalive\n\n")
			flusher.Flush()
		}
	}
}
