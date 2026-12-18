/* json_out.h — JSON Lines event stream (one UTF-8 JSON object per line).
 *
 * Events are formatted by the decoding threads and handed to a bounded
 * queue; a writer thread does the actual I/O. A slow, stopped or missing
 * reader therefore never blocks decoding: when the queue is full the event
 * is dropped and counted (json_out_dropped). */
#ifndef JSON_OUT_H
#define JSON_OUT_H

#include <stddef.h>
#include <stdint.h>

#include "dec406_result.h"

#define JSON_SCHEMA_VERSION 1
#define JSON_QUEUE_CAP 256

#define JSON_MAX_SINKS 4

/* Add one destination, before json_out_start: "-" for standard output,
 * "udp://host:port" (or "udp://[v6]:port") for datagrams, otherwise a file
 * opened in append mode. With "-", the program's own printed output moves to
 * standard error so that standard output carries JSON only. Every event goes
 * to every destination. Returns 0, or -1 on error. */
int json_out_add(const char *dest);
/* Start the writer thread once the destinations are added. */
int json_out_start(const char *station_id);
/* json_out_add(dest) then json_out_start(station_id). */
int json_out_open(const char *dest, const char *station_id);
int json_out_enabled(void);
/* Drain the queue, stop the writer thread and close the destination. */
void json_out_close(void);
unsigned long json_out_dropped(void);

/* frame (accepted) or rejected event for one decoded burst. exclusion is
 * the alert policy's reason name, or NULL. */
void json_out_reception(const dec406_reception_t *rx, const char *exclusion);

typedef struct {
    double uptime_s;
    const char *receiver;
    uint64_t bursts;
    unsigned long overruns;
    unsigned long fgb_drops, sgb_drops;
    double noise_floor;
} json_status_t;
void json_out_status(const json_status_t *st);
void json_out_error(const char *what);

/* alert event: how an alert mail went (sending, then sent or failed).
 * Matches scan_alert_reporter_fn, so it can be passed to
 * scan_alert_set_reporter(). */
#include "scan_alert.h"
void json_out_alert(const scan_alert_report_t *r);

/* Formatting only (no queue): writes one event line, without the newline,
 * into buf. Returns the length, or -1 if it did not fit. For tests. */
int json_format_reception(char *buf, size_t size, const dec406_reception_t *rx,
                          const char *exclusion, const char *station_id,
                          const char *session_id, uint64_t sequence);

#endif
