// Package sqlitefile opens the SQLite database of the standalone dec406-web
// with the pure-Go modernc driver (no CGO).
package sqlitefile

import (
	"database/sql"

	_ "modernc.org/sqlite"
)

// Open opens path in WAL mode, so readers work while one writer inserts.
// ":memory:" gives one connection, since each one would get its own database.
func Open(path string) (*sql.DB, error) {
	db, err := sql.Open("sqlite", path+"?_pragma=journal_mode(WAL)&_pragma=busy_timeout(5000)")
	if err != nil {
		return nil, err
	}
	if path == ":memory:" {
		db.SetMaxOpenConns(1)
	} else {
		db.SetMaxOpenConns(8)
	}
	if err := db.Ping(); err != nil {
		db.Close()
		return nil, err
	}
	return db, nil
}
