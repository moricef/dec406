package main

import (
	"database/sql"
	"encoding/json"
	"errors"
	"fmt"
	"sync"
	"time"

	_ "modernc.org/sqlite"
)

// Event is one line of the dec406 JSON Lines stream (schema_version 1),
// kept whole in Raw; the other fields are the ones the API filters on.
type Event struct {
	ID             int64           `json:"id"`
	SchemaVersion  int             `json:"schema_version"`
	Event          string          `json:"event"`
	StationID      *string         `json:"station_id"`
	SessionID      string          `json:"session_id"`
	Sequence       int64           `json:"sequence"`
	ReceivedAt     *string         `json:"received_at"`
	Time           *string         `json:"time"`
	Generation     *string         `json:"generation"`
	HexID          *string         `json:"hex_id"`
	Valid          *bool           `json:"valid"`
	Reject         *string         `json:"reject"`
	AlertExclusion *string         `json:"alert_exclusion"`
	FrequencyHz    *float64        `json:"frequency_hz"`
	SnrDb          *float64        `json:"snr_db"`
	CountryName    *string         `json:"country_name"`
	Position       *struct {
		Lat float64 `json:"lat"`
		Lon float64 `json:"lon"`
	} `json:"position"`
	Raw json.RawMessage `json:"-"`
}

var knownEvents = map[string]bool{"frame": true, "rejected": true, "status": true, "error": true}

// ParseEvent checks the fields every event must carry.
func ParseEvent(line []byte) (*Event, error) {
	var e Event
	if err := json.Unmarshal(line, &e); err != nil {
		return nil, fmt.Errorf("not JSON: %w", err)
	}
	if e.SchemaVersion != 1 {
		return nil, fmt.Errorf("unsupported schema_version %d", e.SchemaVersion)
	}
	if !knownEvents[e.Event] {
		return nil, fmt.Errorf("unknown event %q", e.Event)
	}
	if e.SessionID == "" || e.Sequence < 1 {
		return nil, errors.New("missing session_id or sequence")
	}
	e.Raw = append(json.RawMessage(nil), line...)
	return &e, nil
}

func (e *Event) station() string {
	if e.StationID == nil || *e.StationID == "" {
		return "(unnamed)"
	}
	return *e.StationID
}

func (e *Event) when() *string {
	if e.ReceivedAt != nil {
		return e.ReceivedAt
	}
	return e.Time
}

// Store keeps every event in SQLite. Missing sequence numbers are counted
// from the stored rows, so late events and restarts are accounted for.
type Store struct {
	db     *sql.DB
	mu     sync.Mutex // serializes writes
	broker *Broker
}

const schema = `
CREATE TABLE IF NOT EXISTS events (
    id INTEGER PRIMARY KEY,
    station TEXT NOT NULL,
    session TEXT NOT NULL,
    sequence INTEGER NOT NULL,
    event TEXT NOT NULL,
    ts TEXT,
    generation TEXT,
    hex_id TEXT,
    valid INTEGER,
    reject TEXT,
    alert_exclusion TEXT,
    frequency_hz REAL,
    snr_db REAL,
    country_name TEXT,
    lat REAL,
    lon REAL,
    raw TEXT NOT NULL,
    ingested_at TEXT NOT NULL,
    UNIQUE (station, session, sequence)
);
CREATE INDEX IF NOT EXISTS events_hex ON events (hex_id);
CREATE INDEX IF NOT EXISTS events_station ON events (station, event, ts);
CREATE INDEX IF NOT EXISTS events_hex_ts ON events (hex_id, ts);
`

func OpenStore(path string, broker *Broker) (*Store, error) {
	db, err := sql.Open("sqlite", path+"?_pragma=journal_mode(WAL)&_pragma=busy_timeout(5000)")
	if err != nil {
		return nil, err
	}
	// WAL lets readers work while one writer inserts; writes are serialized
	// by s.mu and SQLite's busy timeout.
	// An in-memory database exists per connection: keep a single one.
	if path == ":memory:" {
		db.SetMaxOpenConns(1)
	} else {
		db.SetMaxOpenConns(8)
	}
	if _, err := db.Exec(schema); err != nil {
		db.Close()
		return nil, err
	}
	return &Store{db: db, broker: broker}, nil
}

func (s *Store) Close() error { return s.db.Close() }

// Ingest stores one JSON line. A line already stored (same station, session
// and sequence, e.g. a file read twice) is ignored without error.
func (s *Store) Ingest(line []byte) (*Event, error) {
	e, err := ParseEvent(line)
	if err != nil {
		return nil, err
	}
	var lat, lon *float64
	if e.Position != nil {
		lat, lon = &e.Position.Lat, &e.Position.Lon
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	res, err := s.db.Exec(`INSERT OR IGNORE INTO events
        (station, session, sequence, event, ts, generation, hex_id, valid, reject,
         alert_exclusion, frequency_hz, snr_db, country_name, lat, lon, raw, ingested_at)
        VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)`,
		e.station(), e.SessionID, e.Sequence, e.Event, e.when(), e.Generation, e.HexID,
		e.Valid, e.Reject, e.AlertExclusion, e.FrequencyHz, e.SnrDb, e.CountryName,
		lat, lon, string(e.Raw), time.Now().UTC().Format(time.RFC3339Nano))
	if err != nil {
		return nil, err
	}
	if n, _ := res.RowsAffected(); n == 0 {
		return nil, nil
	}
	e.ID, _ = res.LastInsertId()
	if s.broker != nil {
		s.broker.Publish(withID(e))
	}
	return e, nil
}

// withID returns the raw event with the store id added as "id".
func withID(e *Event) []byte {
	var m map[string]json.RawMessage
	if json.Unmarshal(e.Raw, &m) != nil {
		return e.Raw
	}
	m["id"], _ = json.Marshal(e.ID)
	b, _ := json.Marshal(m)
	return b
}

// MissingSequences counts, per station, the sequence numbers absent between
// the lowest and highest one stored for each session.
func (s *Store) MissingSequences() (map[string]int64, error) {
	rows, err := s.db.Query(`SELECT station, SUM(hi - lo + 1 - n) FROM
        (SELECT station, MIN(sequence) lo, MAX(sequence) hi, COUNT(*) n
         FROM events GROUP BY station, session) GROUP BY station`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	out := map[string]int64{}
	for rows.Next() {
		var st string
		var n int64
		if rows.Scan(&st, &n) == nil {
			out[st] = n
		}
	}
	return out, rows.Err()
}
