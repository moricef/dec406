/* json_out.c — JSON Lines event stream, see json_out.h. */
#define _GNU_SOURCE
#include "json_out.h"
#include "diag_log.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <io.h>
#else
#include <netdb.h>
#include <sys/socket.h>
#include <poll.h>
#endif
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEC406_VERSION "10.5"
#define LINE_MAX_BYTES 4096
#ifdef _WIN32
#define OPEN_EXTRA (_O_BINARY | _O_NOINHERIT)
#else
#define OPEN_EXTRA O_CLOEXEC
#endif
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
        case DEC406_DSSS_RECOVERED: return "recovered";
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
        jb_str(&b, "checksum", r->checksum[0] ? r->checksum : NULL);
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

typedef enum { SINK_STREAM, SINK_FILE, SINK_UDP } sink_kind_t;

/* Each output has its own queue and writer thread, so a stalled stdout
 * reader cannot hold back the file or UDP outputs. */
typedef struct {
    sink_kind_t kind;
    int fd;
    int broken;        /* stream closed by the reader: no more writes */
    int failing;       /* file or UDP in an error streak (warned once) */
    char name[96];
    char *q[JSON_QUEUE_CAP];
    unsigned head, count;
    pthread_cond_t avail;
    pthread_t writer;
    int started;
    int finished;      /* the writer thread has ended */
} sink_t;

static struct {
    int enabled;
    sink_t sink[JSON_MAX_SINKS];
    int n_sinks;
    int stdout_taken;
    char station[64];
    char session[17];
    uint64_t sequence;            /* assigned under lock, in queue order */
    pthread_mutex_t lock;
    int stop;
    unsigned long dropped;
} J = { .lock = PTHREAD_MUTEX_INITIALIZER };

static struct timespec stop_at;

static int stop_deadline_passed(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long ms = (now.tv_sec - stop_at.tv_sec) * 1000L +
              (now.tv_nsec - stop_at.tv_nsec) / 1000000L;
    return ms >= CLOSE_GRACE_MS;
}

#ifdef _WIN32
/* Windows cannot poll a pipe: the write may block, and json_out_close()
 * cancels it after CLOSE_GRACE_MS. */
static int write_stream(int fd, const char *line, size_t len) {
    size_t off = 0;
    while (off < len) {
        pthread_mutex_lock(&J.lock);
        int give_up = J.stop && stop_deadline_passed();
        pthread_mutex_unlock(&J.lock);
        if (give_up) return -1;
        int w = _write(fd, line + off, (unsigned)(len - off));
        if (w <= 0) return -1;
        off += (size_t)w;
    }
    return 0;
}
#else
/* Stream (stdout, pipe): wait for room, then write at most PIPE_BUF bytes,
 * which a pipe accepts without blocking, so a reader that keeps the pipe
 * open without reading delays shutdown by CLOSE_GRACE_MS only.
 * Returns 0, or -1 when the stream is closed or the deadline passed. */
static int write_stream(int fd, const char *line, size_t len) {
    size_t off = 0;
    while (off < len) {
        pthread_mutex_lock(&J.lock);
        int give_up = J.stop && stop_deadline_passed();
        pthread_mutex_unlock(&J.lock);
        if (give_up) return -1;
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        int pr = poll(&pfd, 1, 200);
        if (pr < 0 && errno == EINTR) continue;
        if (pr == 0) continue;
        if (pr < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
        size_t chunk = len - off < PIPE_BUF ? len - off : PIPE_BUF;
        ssize_t w = write(fd, line + off, chunk);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

#endif

/* File: an error (disk full, ...) loses this line only; later lines are
 * tried again, so the file resumes once there is room. */
static int write_file(int fd, const char *line, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, line + off, len - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

/* UDP: one datagram per event, never blocking; a silent or unreachable
 * destination loses the datagram and nothing else. */
static int write_udp(int fd, const char *line, size_t len) {
#ifdef _WIN32   /* the socket itself is non-blocking */
    int w = send((SOCKET)fd, line, (int)len, 0);
    if (w == SOCKET_ERROR)
        errno = WSAGetLastError() == WSAECONNRESET ? ECONNREFUSED : EIO;
    return (w == (int)len) ? 0 : -1;
#else
    for (;;) {
        ssize_t w = send(fd, line, len, MSG_DONTWAIT);
        if (w < 0 && errno == EINTR) continue;
        return (w == (ssize_t)len) ? 0 : -1;
    }
#endif
}

static void write_to_sink(sink_t *s, const char *line) {
    size_t len = strlen(line);
    int rc = s->kind == SINK_STREAM ? write_stream(s->fd, line, len)
           : s->kind == SINK_FILE   ? write_file(s->fd, line, len)
           :                          write_udp(s->fd, line, len);
    int err = errno;
    pthread_mutex_lock(&J.lock);
    if (rc != 0) {
        J.dropped++;
        if (s->kind == SINK_STREAM) {
            s->broken = 1;
            DWARN("json: %s closed or failed, further events to it are dropped\n", s->name);
        } else if (!s->failing) {
            s->failing = 1;
            DWARN("json: writing to %s failed (%s), events are dropped until it recovers\n",
                  s->name, strerror(err));
        }
    } else if (s->failing) {
        s->failing = 0;
        DWARN("json: %s recovered\n", s->name);
    }
    pthread_mutex_unlock(&J.lock);
}

static void *writer_main(void *arg) {
    sink_t *s = arg;
    pthread_mutex_lock(&J.lock);
    for (;;) {
        while (!s->count && !J.stop) pthread_cond_wait(&s->avail, &J.lock);
        if (!s->count && J.stop) break;
        char *line = s->q[s->head];
        s->head = (s->head + 1) % JSON_QUEUE_CAP;
        s->count--;
        int broken = s->broken;
        pthread_mutex_unlock(&J.lock);
        if (broken) {
            pthread_mutex_lock(&J.lock);
            J.dropped++;
            pthread_mutex_unlock(&J.lock);
        } else {
            write_to_sink(s, line);
        }
        free(line);
        pthread_mutex_lock(&J.lock);
    }
    s->finished = 1;
    pthread_mutex_unlock(&J.lock);
    return NULL;
}

/* Called with J.lock held: one copy of the line per output; a full or
 * closed output loses its copy only. */
static void enqueue_locked(char *line) {
    for (int k = 0; k < J.n_sinks; k++) {
        sink_t *s = &J.sink[k];
        char *copy = (s->broken || s->count == JSON_QUEUE_CAP) ? NULL : strdup(line);
        if (!copy) {
            J.dropped++;
            continue;
        }
        s->q[(s->head + s->count) % JSON_QUEUE_CAP] = copy;
        s->count++;
        pthread_cond_signal(&s->avail);
    }
    free(line);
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

/* "udp://host:port" or "udp://[v6addr]:port": a connected datagram socket. */
static int open_udp(const char *spec) {
    char host[256];
    const char *hp = spec + 6, *port;
    if (*hp == '[') {
        const char *e = strchr(hp, ']');
        if (!e || e[1] != ':' || (size_t)(e - hp - 1) >= sizeof host) return -1;
        memcpy(host, hp + 1, (size_t)(e - hp - 1));
        host[e - hp - 1] = '\0';
        port = e + 2;
    } else {
        const char *c = strrchr(hp, ':');
        if (!c || (size_t)(c - hp) >= sizeof host || c == hp) return -1;
        memcpy(host, hp, (size_t)(c - hp));
        host[c - hp] = '\0';
        port = c + 1;
    }
    char *end = NULL;
    long pn = strtol(port, &end, 10);
    if (!*port || *end || pn < 1 || pn > 65535) return -1;
#ifdef _WIN32
    static int wsa_started;
    if (!wsa_started) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return -1;
        wsa_started = 1;
    }
#endif
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM,
                              .ai_flags = AI_NUMERICSERV };
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port, &hints, &res) != 0) return -1;
    int fd = -1;
    for (struct addrinfo *a = res; a && fd < 0; a = a->ai_next) {
#ifdef _WIN32
        /* Windows handles fit in 32 bits, sockets included */
        SOCKET so = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        u_long nonblocking = 1;
        if (so == INVALID_SOCKET) continue;
        if (connect(so, a->ai_addr, (int)a->ai_addrlen) != 0 ||
            ioctlsocket(so, FIONBIO, &nonblocking) != 0) {
            closesocket(so);
            continue;
        }
        fd = (int)so;
#else
        fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd >= 0 && connect(fd, a->ai_addr, a->ai_addrlen) != 0) {
            close(fd);
            fd = -1;
        }
#endif
    }
    freeaddrinfo(res);
    return fd;
}

int json_out_add(const char *dest) {
    if (!dest || !*dest || J.enabled || J.n_sinks == JSON_MAX_SINKS) return -1;
    sink_t *s = &J.sink[J.n_sinks];
    *s = (sink_t){ .fd = -1 };
    pthread_cond_init(&s->avail, NULL);
    snprintf(s->name, sizeof s->name, "%s", strcmp(dest, "-") == 0 ? "stdout" : dest);
    if (strcmp(dest, "-") == 0) {
        if (J.stdout_taken) return -1;
        s->kind = SINK_STREAM;
        s->fd = dup(STDOUT_FILENO);
        if (s->fd < 0) return -1;
        fflush(stdout);
        dup2(STDERR_FILENO, STDOUT_FILENO);   /* human-readable output to stderr */
        J.stdout_taken = 1;
    } else if (strncmp(dest, "udp://", 6) == 0) {
        s->kind = SINK_UDP;
        s->fd = open_udp(dest);
        if (s->fd < 0) return -1;
    } else {
        s->kind = SINK_FILE;
        s->fd = open(dest, O_WRONLY | O_CREAT | O_APPEND | OPEN_EXTRA, 0644);
        if (s->fd < 0) return -1;
    }
    J.n_sinks++;
    return 0;
}

int json_out_start(const char *station_id) {
    if (J.enabled || J.n_sinks == 0) return -1;
    pthread_mutex_lock(&J.lock);
    J.stop = 0;
    J.dropped = 0;
    J.sequence = 0;
    pthread_mutex_unlock(&J.lock);
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    copy_utf8(J.station, sizeof J.station, station_id ? station_id : "");
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    unsigned long long seed = ((unsigned long long)ts.tv_sec << 20) ^
                              (unsigned long long)ts.tv_nsec ^
                              ((unsigned long long)getpid() << 40);
    snprintf(J.session, sizeof J.session, "%016llx", seed);
    for (int k = 0; k < J.n_sinks; k++) {
        if (pthread_create(&J.sink[k].writer, NULL, writer_main, &J.sink[k]) != 0) {
            pthread_mutex_lock(&J.lock);
            J.stop = 1;
            for (int m = 0; m < k; m++) pthread_cond_signal(&J.sink[m].avail);
            pthread_mutex_unlock(&J.lock);
            for (int m = 0; m < k; m++) pthread_join(J.sink[m].writer, NULL);
            return -1;
        }
        J.sink[k].started = 1;
    }
    J.enabled = 1;
    return 0;
}

int json_out_open(const char *dest, const char *station_id) {
    if (json_out_add(dest) != 0) return -1;
    return json_out_start(station_id);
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
    for (int k = 0; k < J.n_sinks; k++) pthread_cond_signal(&J.sink[k].avail);
    pthread_mutex_unlock(&J.lock);
    for (int k = 0; k < J.n_sinks; k++) {
#ifdef _WIN32
        /* A stdout reader that stopped reading blocks the writer in _write():
         * cancel it after the grace period, and if that does not free it
         * leave the thread to the end of the process. */
        int finished = !J.sink[k].started;
        for (int late = 0; !finished && late < 50; ) {
            pthread_mutex_lock(&J.lock);
            finished = J.sink[k].finished;
            int expired = stop_deadline_passed();
            pthread_mutex_unlock(&J.lock);
            if (finished) break;
            if (expired) {
                CancelSynchronousIo((HANDLE)pthread_gethandle(J.sink[k].writer));
                late++;
            }
            Sleep(10);
        }
        if (!finished) {
            pthread_mutex_lock(&J.lock);
            J.dropped += J.sink[k].count + 1;
            pthread_mutex_unlock(&J.lock);
            pthread_detach(J.sink[k].writer);
            continue;   /* its descriptor and queue are still in use */
        }
#endif
        if (J.sink[k].started) pthread_join(J.sink[k].writer, NULL);
#ifdef _WIN32
        if (J.sink[k].kind == SINK_UDP) closesocket((SOCKET)J.sink[k].fd);
        else
#endif
        close(J.sink[k].fd);
        pthread_cond_destroy(&J.sink[k].avail);
    }
    J.n_sinks = 0;
    J.stdout_taken = 0;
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

/* An alert line may carry the whole mail text: it gets a larger buffer. */
#define ALERT_LINE_MAX 16384

void json_out_alert(const scan_alert_report_t *r) {
    if (!J.enabled || !r) return;
    char *line = malloc(ALERT_LINE_MAX);
    if (!line) return;
    pthread_mutex_lock(&J.lock);
    jbuf_t b = { line, 0, ALERT_LINE_MAX - 2, 0 };
    jb_header(&b, "alert", J.station, J.session, ++J.sequence);
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    jb_time(&b, "time", &now);
    jb_int(&b, "alert_id", (long)r->alert_id);
    jb_str(&b, "generation", r->type);
    jb_str(&b, "hex_id", r->hex_id && *r->hex_id ? r->hex_id : NULL);
    jb_num(&b, "frequency_hz", r->freq_mhz * 1e6, 0);
    jb_bool(&b, "test_mode", r->test_mode);
    jb_str(&b, "status", r->status);
    jb_key(&b, "exit_code");
    if (strcmp(r->status, "sending") == 0 || strcmp(r->status, "requested") == 0) jb_raw(&b, "null");
    else jb_raw(&b, "%d", r->exit_code);
    if (r->subject) jb_str(&b, "subject", r->subject);
    if (r->body) jb_str(&b, "body", r->body);
    jb_raw(&b, "}");
    if (b.over) {
        free(line);
        J.dropped++;
    } else {
        line[b.n] = '\n';
        line[b.n + 1] = '\0';
        enqueue_locked(line);
    }
    pthread_mutex_unlock(&J.lock);
}
