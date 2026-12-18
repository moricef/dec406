/* json_out.c — JSON Lines event stream, see json_out.h. */
#define _GNU_SOURCE
#include "json_out.h"
#include "diag_log.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEC406_VERSION "10.3"
#define LINE_MAX_BYTES 4096
#define CLOSE_GRACE_MS 2000   /* time left to a stalled reader at shutdown */

/* ---------- formatting ---------- */

typedef struct { char *p; size_t n, cap; int over; } jbuf_t;

static void jb_raw(jbuf_t *b, const char *fmt, ...) {
    if (b->over) return;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
    va_end(ap);
    if (k < 0 || (size_t)k >= b->cap - b->n) { b->over = 1; return; }
    b->n += (size_t)k;
}

static void jb_str_value(jbuf_t *b, const char *s) {
    if (!s) { jb_raw(b, "null"); return; }
    jb_raw(b, "\"");
    for (const unsigned char *c = (const unsigned char *)s; *c && !b->over; c++) {
        if (*c == '"' || *c == '\\') jb_raw(b, "\\%c", *c);
        else if (*c < 0x20) jb_raw(b, "\\u%04x", *c);
        else jb_raw(b, "%c", *c);
    }
    jb_raw(b, "\"");
}

static void jb_key(jbuf_t *b, const char *k) { jb_raw(b, ",\"%s\":", k); }
static void jb_str(jbuf_t *b, const char *k, const char *v) { jb_key(b, k); jb_str_value(b, v); }
static void jb_int(jbuf_t *b, const char *k, long v) { jb_key(b, k); jb_raw(b, "%ld", v); }
static void jb_bool(jbuf_t *b, const char *k, int v) { jb_key(b, k); jb_raw(b, v ? "true" : "false"); }
static void jb_num(jbuf_t *b, const char *k, double v, int prec) {
    jb_key(b, k);
    if (isfinite(v)) jb_raw(b, "%.*f", prec, v); else jb_raw(b, "null");
}

static void jb_time(jbuf_t *b, const char *k, const struct timespec *ts) {
    jb_key(b, k);
    if (!ts || (ts->tv_sec == 0 && ts->tv_nsec == 0)) { jb_raw(b, "null"); return; }
    struct tm tm;
    gmtime_r(&ts->tv_sec, &tm);
    jb_raw(b, "\"%04d-%02d-%02dT%02d:%02d:%02d.%03ldZ\"", tm.tm_year + 1900,
           tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
           ts->tv_nsec / 1000000L);
}

/* SGB bits use the 63-digit T.018 form (2 zero pad bits in front). */
static void jb_bits_hex(jbuf_t *b, const char *k, const uint8_t *bits, int n,
                        int pad) {
    jb_key(b, k);
    if (n <= 0) { jb_raw(b, "null"); return; }
    jb_raw(b, "\"");
    int total = n + pad, digits = (total + 3) / 4;
    for (int d = 0; d < digits; d++) {
        int nib = 0;
        for (int i = 0; i < 4; i++) {
            int j = 4 * d + i - pad;
            nib = (nib << 1) | ((j >= 0 && j < n) ? (bits[j] & 1) : 0);
        }
        jb_raw(b, "%c", "0123456789ABCDEF"[nib]);
    }
    jb_raw(b, "\"");
}

static const char *reject_name(dec406_reject_t r) {
    switch (r) {
        case DEC406_REJECT_NONE:          return NULL;
        case DEC406_REJECT_NO_SYNC:       return "no_sync";
        case DEC406_REJECT_FRAME_SYNC:    return "frame_sync";
        case DEC406_REJECT_BCH1:          return "bch1";
        case DEC406_REJECT_BCH2:          return "bch2";
        case DEC406_REJECT_SYNC_PATTERN:  return "sync_pattern";
        case DEC406_REJECT_UNKNOWN_MID:   return "unknown_mid";
        case DEC406_REJECT_CW_UNRELIABLE: return "cw_unreliable";
        case DEC406_REJECT_BCH:           return "bch";
        case DEC406_REJECT_DEGENERATE:    return "degenerate";
        case DEC406_REJECT_NOT_EVALUATED: return "not_evaluated";
    }
    return "unknown";
}

static const char *dsss_status_name(dec406_dsss_status_t s) {
    switch (s) {
        case DEC406_DSSS_NONE:      return "none";
        case DEC406_DSSS_VALIDATED: return "validated";
        case DEC406_DSSS_DOUBTFUL:  return "doubtful";
        case DEC406_DSSS_FALLBACK:  return "fallback";
    }
    return "unknown";
}

static void jb_header(jbuf_t *b, const char *event, const char *station,
                      const char *session, uint64_t seq) {
    jb_raw(b, "{\"schema_version\":%d", JSON_SCHEMA_VERSION);
    jb_str(b, "event", event);
    jb_str(b, "decoder_version", DEC406_VERSION);
    jb_str(b, "station_id", station && *station ? station : NULL);
    jb_str(b, "session_id", session);
    jb_key(b, "sequence");
    jb_raw(b, "%llu", (unsigned long long)seq);
}

int json_format_reception(char *buf, size_t size, const dec406_reception_t *rx,
                          const char *exclusion, const char *station_id,
                          const char *session_id, uint64_t sequence) {
    jbuf_t b = { buf, 0, size, 0 };
    const dec406_result_t *r = &rx->result;
    int sgb = (r->generation == DEC406_GEN_SGB);

    jb_header(&b, r->valid ? "frame" : "rejected", station_id, session_id, sequence);
    jb_str(&b, "source", "radio");
    jb_key(&b, "burst_id");
    jb_raw(&b, "%llu", (unsigned long long)rx->burst_id);
    jb_time(&b, "received_at", &rx->received_at);
    jb_time(&b, "decoded_at", &rx->decoded_at);
    jb_num(&b, "frequency_hz", rx->frequency_hz, 0);
    jb_num(&b, "snr_db", rx->snr_db, 1);
    jb_str(&b, "generation", sgb ? "SGB" : r->generation == DEC406_GEN_FGB ? "FGB" : NULL);
    jb_bool(&b, "valid", r->valid);
    jb_str(&b, "reject", reject_name(r->reject));
    jb_key(&b, "bch_valid");
    jb_raw(&b, r->bch_valid == DEC406_BCH_NOT_EVALUATED ? "null" : r->bch_valid ? "true" : "false");
    jb_int(&b, "n_bits", r->n_bits);
    jb_bits_hex(&b, "received_hex", r->received, r->n_received, sgb ? 2 : 0);
    jb_str(&b, "corrected_hex", r->corrected_hex[0] ? r->corrected_hex : NULL);

    jb_key(&b, "bch");
    jb_raw(&b, "{\"corrected_bits\":%d", r->corrected_bits);
    if (!sgb) {
        jb_int(&b, "bch1_corrected", r->bch1_corrected);
        jb_key(&b, "bch2_corrected");
        if (r->bch2_corrected < 0) jb_raw(&b, "null"); else jb_raw(&b, "%d", r->bch2_corrected);
    }
    jb_str(&b, "confidence", r->confidence == DEC406_CONF_DOUBTFUL ? "doubtful" : "clean");
    jb_raw(&b, "}");

    if (r->valid) {
        jb_str(&b, "hex_id", r->hex_id);
        jb_int(&b, "country", r->country);
        jb_str(&b, "country_name", r->country_name);
        if (!sgb) {
            jb_int(&b, "protocol", r->protocol);
            jb_str(&b, "protocol_name", r->protocol_name);
        } else {
            jb_int(&b, "beacon_type", r->beacon_type);
            jb_str(&b, "beacon_type_name", r->beacon_type_name);
            jb_int(&b, "tac", r->tac);
            jb_int(&b, "serial", r->serial);
            jb_bool(&b, "homing", r->homing);
            jb_bool(&b, "rls", r->rls);
            jb_int(&b, "rotating_field", r->rotating_field);
        }
        jb_str(&b, "identification", r->identification);
        jb_bool(&b, "self_test", r->self_test);
        jb_bool(&b, "test_protocol", r->test_protocol);
        if (!sgb) {
            jb_bool(&b, "orbitography", r->orbitography);
            jb_bool(&b, "id_not_available", r->id_not_available);
        }
        jb_key(&b, "position");
        if (r->has_position) {
            jb_raw(&b, "{\"lat\":%.5f,\"lon\":%.5f", r->lat, r->lon);
            if (!sgb) jb_raw(&b, ",\"base_lat\":%.5f,\"base_lon\":%.5f", r->base_lat, r->base_lon);
            jb_raw(&b, "}");
        } else {
            jb_raw(&b, "null");
        }
        jb_bool(&b, "position_default", r->position_default);
    }
    if (!sgb && r->frame_sync >= 0) {
        jb_key(&b, "frame_sync");
        jb_raw(&b, "{\"bits\":%d,\"dist_normal\":%d,\"dist_self_test\":%d}",
               r->frame_sync, r->sync_dist_normal, r->sync_dist_self_test);
    }

    jb_key(&b, "demodulation");
    if (sgb) {
        jb_raw(&b, "{\"status\":\"%s\",\"nerr\":%d,\"wide_loop\":%s,\"timing_offset\":%d",
               dsss_status_name(rx->dsss.status), rx->dsss.nerr,
               rx->dsss.wide_loop ? "true" : "false", rx->dsss.timing_offset);
        jb_num(&b, "z_score", rx->dsss.z_score, 1);
        jb_bool(&b, "self_test_prn", rx->dsss.self_test_prn);
        jb_raw(&b, "}");
    } else {
        jb_raw(&b, "{\"polarity_flipped\":%s}", rx->fgb.polarity_flipped ? "true" : "false");
    }
    jb_str(&b, "alert_exclusion", exclusion);
    jb_raw(&b, "}");
    return b.over ? -1 : (int)b.n;
}

/* ---------- queue and writer ---------- */

static struct {
    int enabled;
    int fd;
    int broken;
    char station[64];
    char session[17];
    uint64_t sequence;            /* assigned under lock, in queue order */
    pthread_mutex_t lock;
    pthread_cond_t avail;
    char *q[JSON_QUEUE_CAP];
    unsigned head, count;
    int stop;
    unsigned long dropped;
    pthread_t writer;
} J = { .lock = PTHREAD_MUTEX_INITIALIZER, .avail = PTHREAD_COND_INITIALIZER, .fd = -1 };

static struct timespec stop_at;

static int stop_deadline_passed(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long ms = (now.tv_sec - stop_at.tv_sec) * 1000L +
              (now.tv_nsec - stop_at.tv_nsec) / 1000000L;
    return ms >= CLOSE_GRACE_MS;
}

static void *writer_main(void *arg) {
    (void)arg;
    pthread_mutex_lock(&J.lock);
    for (;;) {
        while (!J.count && !J.stop) pthread_cond_wait(&J.avail, &J.lock);
        if (!J.count && J.stop) break;
        char *line = J.q[J.head];
        J.head = (J.head + 1) % JSON_QUEUE_CAP;
        J.count--;
        int broken = J.broken;
        pthread_mutex_unlock(&J.lock);

        /* Wait for room, then write at most PIPE_BUF bytes, which a pipe
         * accepts without blocking: a reader that keeps the pipe open
         * without reading can then delay shutdown by CLOSE_GRACE_MS only. */
        size_t len = strlen(line), off = 0;
        while (!broken && off < len) {
            /* The deadline also applies to a slow reader that keeps up. */
            pthread_mutex_lock(&J.lock);
            int give_up = J.stop && stop_deadline_passed();
            pthread_mutex_unlock(&J.lock);
            if (give_up) { broken = 1; break; }
            struct pollfd pfd = { .fd = J.fd, .events = POLLOUT };
            int pr = poll(&pfd, 1, 200);
            if (pr < 0 && errno == EINTR) continue;
            if (pr == 0) continue;
            if (pr < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                broken = 1;
                break;
            }
            size_t chunk = len - off < PIPE_BUF ? len - off : PIPE_BUF;
            ssize_t w = write(J.fd, line + off, chunk);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) broken = 1; else off += (size_t)w;
        }
        free(line);

        pthread_mutex_lock(&J.lock);
        if (broken && !J.broken) {
            J.broken = 1;
            DWARN("json: output closed or failed, further events are dropped\n");
        }
        if (broken) J.dropped++;
    }
    pthread_mutex_unlock(&J.lock);
    return NULL;
}

/* Called with J.lock held. */
static void enqueue_locked(char *line) {
    if (J.broken || J.count == JSON_QUEUE_CAP) {
        J.dropped++;
        free(line);
        return;
    }
    J.q[(J.head + J.count) % JSON_QUEUE_CAP] = line;
    J.count++;
    pthread_cond_signal(&J.avail);
}

/* Copy at most size-1 bytes of valid UTF-8: invalid bytes become '?' and a
 * sequence that would be cut by the size limit is left out. */
static void copy_utf8(char *dst, size_t size, const char *src) {
    size_t o = 0;
    const unsigned char *s = (const unsigned char *)src;
    while (*s && o + 1 < size) {
        /* RFC 3629: no overlong forms, no surrogates, nothing above U+10FFFF */
        int len = *s < 0x80 ? 1 : (*s >= 0xC2 && *s <= 0xDF) ? 2 :
                  (*s >= 0xE0 && *s <= 0xEF) ? 3 : (*s >= 0xF0 && *s <= 0xF4) ? 4 : 0;
        int ok = len > 0;
        for (int i = 1; ok && i < len; i++) ok = (s[i] & 0xC0) == 0x80;
        if (ok && len == 3 && *s == 0xE0 && s[1] < 0xA0) ok = 0;
        if (ok && len == 3 && *s == 0xED && s[1] > 0x9F) ok = 0;
        if (ok && len == 4 && *s == 0xF0 && s[1] < 0x90) ok = 0;
        if (ok && len == 4 && *s == 0xF4 && s[1] > 0x8F) ok = 0;
        if (!ok) { dst[o++] = '?'; s++; continue; }
        if (o + (size_t)len >= size) break;
        memcpy(dst + o, s, (size_t)len);
        o += (size_t)len;
        s += len;
    }
    dst[o] = '\0';
}

int json_out_open(const char *dest, const char *station_id) {
    if (!dest || !*dest || J.enabled) return -1;
    pthread_mutex_lock(&J.lock);
    J.stop = J.broken = 0;
    J.head = J.count = 0;
    J.dropped = 0;
    J.sequence = 0;
    pthread_mutex_unlock(&J.lock);
    if (strcmp(dest, "-") == 0) {
        J.fd = dup(STDOUT_FILENO);
        if (J.fd < 0) return -1;
        fflush(stdout);
        dup2(STDERR_FILENO, STDOUT_FILENO);   /* human-readable output to stderr */
    } else {
        J.fd = open(dest, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (J.fd < 0) return -1;
    }
    signal(SIGPIPE, SIG_IGN);
    copy_utf8(J.station, sizeof J.station, station_id ? station_id : "");
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    unsigned long long seed = ((unsigned long long)ts.tv_sec << 20) ^
                              (unsigned long long)ts.tv_nsec ^
                              ((unsigned long long)getpid() << 40);
    snprintf(J.session, sizeof J.session, "%016llx", seed);
    if (pthread_create(&J.writer, NULL, writer_main, NULL) != 0) {
        close(J.fd);
        J.fd = -1;
        return -1;
    }
    J.enabled = 1;
    return 0;
}

int json_out_enabled(void) { return J.enabled; }

unsigned long json_out_dropped(void) {
    pthread_mutex_lock(&J.lock);
    unsigned long d = J.dropped;
    pthread_mutex_unlock(&J.lock);
    return d;
}

void json_out_close(void) {
    if (!J.enabled) return;
    pthread_mutex_lock(&J.lock);
    clock_gettime(CLOCK_MONOTONIC, &stop_at);
    J.stop = 1;
    pthread_cond_signal(&J.avail);
    pthread_mutex_unlock(&J.lock);
    pthread_join(J.writer, NULL);
    close(J.fd);
    J.fd = -1;
    J.enabled = 0;
}

static char *new_line(void) { return malloc(LINE_MAX_BYTES); }

/* Called with J.lock held: the sequence number was taken under the same
 * lock, so events reach the output in sequence order. */
static void finish_locked(char *line, int n) {
    if (n < 0 || n + 2 > LINE_MAX_BYTES) {
        free(line);
        J.dropped++;
        return;
    }
    line[n] = '\n';
    line[n + 1] = '\0';
    enqueue_locked(line);
}

void json_out_reception(const dec406_reception_t *rx, const char *exclusion) {
    if (!J.enabled || !rx) return;
    char *line = new_line();
    if (!line) return;
    pthread_mutex_lock(&J.lock);
    int n = json_format_reception(line, LINE_MAX_BYTES - 2, rx, exclusion, J.station,
                                  J.session, ++J.sequence);
    finish_locked(line, n);
    pthread_mutex_unlock(&J.lock);
}

void json_out_status(const json_status_t *st) {
    if (!J.enabled || !st) return;
    char *line = new_line();
    if (!line) return;
    unsigned long dropped = json_out_dropped();
    pthread_mutex_lock(&J.lock);
    jbuf_t b = { line, 0, LINE_MAX_BYTES - 2, 0 };
    jb_header(&b, "status", J.station, J.session, ++J.sequence);
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    jb_time(&b, "time", &now);
    jb_num(&b, "uptime_s", st->uptime_s, 0);
    jb_str(&b, "receiver", st->receiver);
    jb_key(&b, "bursts");
    jb_raw(&b, "%llu", (unsigned long long)st->bursts);
    jb_int(&b, "ring_overruns", (long)st->overruns);
    jb_int(&b, "fgb_drops", (long)st->fgb_drops);
    jb_int(&b, "sgb_drops", (long)st->sgb_drops);
    jb_int(&b, "json_drops", (long)dropped);
    jb_num(&b, "noise_floor", st->noise_floor, 3);
    jb_raw(&b, "}");
    finish_locked(line, b.over ? -1 : (int)b.n);
    pthread_mutex_unlock(&J.lock);
}

void json_out_error(const char *what) {
    if (!J.enabled) return;
    char *line = new_line();
    if (!line) return;
    pthread_mutex_lock(&J.lock);
    jbuf_t b = { line, 0, LINE_MAX_BYTES - 2, 0 };
    jb_header(&b, "error", J.station, J.session, ++J.sequence);
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    jb_time(&b, "time", &now);
    jb_str(&b, "message", what);
    jb_raw(&b, "}");
    finish_locked(line, b.over ? -1 : (int)b.n);
    pthread_mutex_unlock(&J.lock);
}
