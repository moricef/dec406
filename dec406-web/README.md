# dec406-web

Collects the JSON Lines events of one or more `dec406_scan` stations
(`--json`, schema in `../docs/json_events.schema.json`), keeps them in a
SQLite database and serves them over HTTP. Pure Go, no C toolchain needed.

```bash
cd dec406-web && go build -o dec406-web .

# a local scanner sending over UDP
../build/dec406_scan 406.0M 406.1M --json udp://127.0.0.1:4060 &
./dec406-web -udp 127.0.0.1:4060

# a remote station writing a file (e.g. firmin)
ssh firmin tail -F /home/firmin/dec406_events.jsonl | ./dec406-web -stdin
```

Then open http://127.0.0.1:8406/ : the station state, the receptions as they
arrive (newest first, by reception time) and one line per beacon, with the
alert status of each frame in plain words, and a map of the beacons that
carry a position, coloured by alert status (beacons less than 100 m apart share
one marker that lists them all). The map tiles come from OpenStreetMap, so the
map needs Internet access; the rest of the page does not.

The page is built from `ui/` (Svelte) and compiled into the binary; after
changing it, run `npm install && npm run build` in `ui/`, then `go build` again.
`npm run dev` in `ui/` serves it with live reload and forwards `/api` to a
dec406-web running on 127.0.0.1:8406.

Options: `-http` (default `127.0.0.1:8406`, local access only), `-udp ADDR`,
`-stdin`, `-db FILE` (default `dec406.db`). Both sources can be used at once.

| Endpoint | Content |
|---|---|
| `GET /api/v1/events?limit=&before_id=&station=&event=` | events as written by dec406, newest first, with a store `id` |
| `GET /api/v1/beacons` | one entry per Hex ID seen in a frame: counts, first/last seen, latest frequency, SNR, alert exclusion, position |
| `GET /api/v1/stations` | per station: frames, rejected, errors, missing sequence numbers, latest status |
| `GET /api/v1/stream` | Server-Sent Events, one `data:` line per new event |

An event already stored (same station, session and sequence) is ignored, so
a file can be read again safely. `go test ./...` runs the tests.
