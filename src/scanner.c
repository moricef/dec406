#define _GNU_SOURCE
#include "scanner.h"
#include "compat.h"
#include "dec406.h"
#include "diag_log.h"
#include "dsss_demod.h"
#include "fgb_iq_demod.h"
#include "scan_alert.h"
#include "json_out.h"
#include <complex.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include <unistd.h>

#define NF_ALPHA 0.02
#define DET_FACTOR 7.0
#define SMOOTH_W 128
#define SMOOTH_FACTOR 1.4
#define MIN_CLUSTER 2
#define MAX_CLUSTER 600
#define CENTER_TOL 40
#define ON_FRAMES 4
#define OFF_FRAMES 16
#define WARMUP_FRAMES 64
#define BURST_AVG 24
#define BW_SPLIT_HZ 20000.0
#define BURST_BW_MAX 150000.0
#define FGB_DUR_MIN 0.35
#define FGB_DUR_MAX 0.80
#define SGB_DUR_MIN 0.80
#define SGB_DUR_MAX 1.25
#define HEARTBEAT_S 15

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t data_avail = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t output_lock = PTHREAD_MUTEX_INITIALIZER;
/* scan_alert keeps static state (Hex ID buffer, repeat table, mail counter):
 * hold this from the Hex ID extraction to the send. */
static pthread_mutex_t alert_lock = PTHREAD_MUTEX_INITIALIZER;

static int ring_lost(uint64_t start, uint64_t wr) {
    return wr - start > SCANNER_RING_SAMPLES - SCANNER_RING_GUARD;
}

static void output_printf(const char *fmt, ...) {
    va_list ap;
    pthread_mutex_lock(&output_lock);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
    pthread_mutex_unlock(&output_lock);
}

static const char *timestr(time_t t) {
    static char b[16];
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(b, sizeof b, "%H:%M:%S", &tm);
    return b;
}

static const char *timestr_ms(void) {
    static char b[24];
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    int n = (int)strftime(b, sizeof b, "%H:%M:%S", &tm);
    snprintf(b + n, sizeof b - n, ".%03ld", ts.tv_nsec / 1000000L);
    return b;
}

static void fft(float complex *x, int n) {
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) { float complex t = x[i]; x[i] = x[j]; x[j] = t; }
    }
    for (int len = 2; len <= n; len <<= 1) {
        double ang = -2.0 * M_PI / len;
        float complex wl = cosf(ang) + sinf(ang) * I;
        for (int i = 0; i < n; i += len) {
            float complex w = 1.0f;
            for (int k = 0; k < len / 2; k++) {
                float complex u = x[i + k];
                float complex v = x[i + k + len / 2] * w;
                x[i + k] = u + v;
                x[i + k + len / 2] = u - v;
                w *= wl;
            }
        }
    }
}

typedef void (*decode_print_fn)(const uint8_t *, int, dec406_result_t *);
/* Prints header then the decoded frame without letting the other worker print
 * in between. Returns the frame text, without the header. */
static char *capture_decode(const char *header, decode_print_fn fn,
                            const uint8_t *bits, int n, dec406_result_t *res) {
    pthread_mutex_lock(&output_lock);
    fputs(header, stdout);
    fflush(stdout);
    FILE *tmp = compat_tmpfile();
    if (!tmp) {
        fn(bits, n, res);
        pthread_mutex_unlock(&output_lock);
        return NULL;
    }
    int saved = dup(STDOUT_FILENO);
    if (saved < 0) {
        fclose(tmp);
        fn(bits, n, res);
        pthread_mutex_unlock(&output_lock);
        return NULL;
    }
    dup2(fileno(tmp), STDOUT_FILENO);
    fn(bits, n, res);
    fflush(stdout);
    dup2(saved, STDOUT_FILENO);
    close(saved);
    fseek(tmp, 0, SEEK_END);
    long sz = ftell(tmp);
    rewind(tmp);
    char *buf = (sz >= 0) ? malloc((size_t)sz + 1) : NULL;
    if (buf) {
        size_t nread = fread(buf, 1, (size_t)sz, tmp);
        buf[nread] = '\0';
        fputs(buf, stdout);
    }
    fclose(tmp);
    fflush(stdout);
    pthread_mutex_unlock(&output_lock);
    return buf;
}

static void wipeoff_window(float complex *samples, size_t n, uint32_t samp_rate,
                           double offset_hz) {
    double w = 2.0 * M_PI * offset_hz / (double)samp_rate;
    for (size_t i = 0; i < n; i++) {
        double ph = w * (double)i;
        float complex lo = cosf(ph) - sinf(ph) * I;
        samples[i] *= lo;
    }
}

static const char *decode_type_name(scanner_decode_type_t type) {
    return type == SCANNER_DECODE_SGB ? "SGB" : "FGB";
}

/* Called before copying the IQ window. The detector is the only producer, so
 * a free slot seen here is still free in decode_enqueue(). */
static int decode_has_room(scanner_t *s, scanner_decode_type_t type) {
    scanner_decode_queue_t *q = &s->decode_q[type];
    pthread_mutex_lock(&s->decode_lock);
    int room = q->count < q->cap;
    unsigned long drops = room ? q->drops : ++q->drops;
    pthread_mutex_unlock(&s->decode_lock);
    if (!room)
        DWARN("WARNING: %s decode queue full, dropping burst (%lu)\n",
              decode_type_name(type), drops);
    return room;
}

/* Takes ownership of job->samples. */
static void decode_enqueue(scanner_t *s, scanner_decode_type_t type,
                           const scanner_decode_job_t *job) {
    scanner_decode_queue_t *q = &s->decode_q[type];
    pthread_mutex_lock(&s->decode_lock);
    int accept = s->running && q->count < q->cap;
    if (accept) {
        q->jobs[(q->head + q->count) % q->cap] = *job;
        q->count++;
        pthread_cond_signal(&q->avail);
    } else {
        q->abandoned++;
    }
    pthread_mutex_unlock(&s->decode_lock);
    if (!accept) free(job->samples);
}

/* Number the burst and date its start: wall clock now, minus the samples
 * written to the ring since the burst began. */
static void stamp_job(scanner_t *s, scanner_decode_job_t *job,
                      uint64_t start, uint64_t wr, const struct timespec *at_wr) {
    job->burst_id = ++s->bursts;
    job->received_at = *at_wr;
    double back = (double)(wr - start) / s->samp_rate;
    long long ns = (long long)job->received_at.tv_sec * 1000000000LL
                 + job->received_at.tv_nsec - (long long)(back * 1e9);
    job->received_at.tv_sec = (time_t)(ns / 1000000000LL);
    job->received_at.tv_nsec = (long)(ns % 1000000000LL);
}

static void init_reception(scanner_t *s, const scanner_decode_job_t *job,
                           dec406_reception_t *rx) {
    *rx = (dec406_reception_t){0};
    rx->burst_id = job->burst_id;
    rx->frequency_hz = s->center_hz + job->offset_hz;
    rx->snr_db = job->snr_db;
    rx->received_at = job->received_at;
}

static void queue_sgb(scanner_t *s, uint64_t start, uint64_t len,
                      double offset_hz, double snr_db) {
    uint64_t head = (uint64_t)(0.20 * s->samp_rate);
    uint64_t tail = (uint64_t)(0.20 * s->samp_rate);
    if (head > start) head = start;
    uint64_t ext_start = start - head;
    uint64_t ext_len = head + len + tail;

    struct timespec at_wr;
    pthread_mutex_lock(&lock);
    uint64_t wr = s->wr;
    clock_gettime(CLOCK_REALTIME, &at_wr);
    pthread_mutex_unlock(&lock);
    if (ring_lost(ext_start, wr)) {
        DWARN("WARNING: SGB window overwritten\n");
        return;
    }
    if (ext_start + ext_len > wr) ext_len = wr - ext_start;
    if (!decode_has_room(s, SCANNER_DECODE_SGB)) return;

    float complex *win = malloc((size_t)ext_len * sizeof(float complex));
    if (!win) { DWARN("WARNING: SGB alloc failed\n"); return; }

    for (uint64_t i = 0; i < ext_len; i++)
        win[i] = s->ring[(ext_start + i) & SCANNER_RING_MASK];

    scanner_decode_job_t job = {
        .samples = win,
        .n_samples = (size_t)ext_len,
        .head_samples = 0,
        .offset_hz = offset_hz,
        .snr_db = snr_db,
    };
    stamp_job(s, &job, start, wr, &at_wr);
    decode_enqueue(s, SCANNER_DECODE_SGB, &job);
}

static void decode_sgb_window(scanner_t *s, scanner_decode_job_t *job) {
    wipeoff_window(job->samples, job->n_samples, s->samp_rate, job->offset_hz);

    uint8_t bits[DSSS_PAYLOAD_BITS + DSSS_PARITY_BITS];
    memset(bits, 0, sizeof bits);
    float z = 0.0f;
    float fs = (float)s->samp_rate;
    despread_prn_mode_t prn_mode = DESPREAD_PRN_NORMAL;
    dec406_reception_t rx;
    init_reception(s, job, &rx);
    int rc = dsss_receive_burst_info(job->samples, job->n_samples, fs / 38400.0f, fs,
                                     0, bits, &z, &prn_mode, &rx.dsss);
    dec406_result_init(&rx.result, DEC406_GEN_SGB, 0);
    rx.result.reject = DEC406_REJECT_NO_SYNC;
    clock_gettime(CLOCK_REALTIME, &rx.decoded_at);

    if (rc == 0) {
        if (getenv("DUMP_OK")) {
            time_t now = time(NULL);
            struct tm tmv;
            localtime_r(&now, &tmv);
            char path[128];
            snprintf(path, sizeof path, "sgb_ok_%02d%02d%02d_%.0fHz.cf32",
                     tmv.tm_hour, tmv.tm_min, tmv.tm_sec, job->offset_hz);
            FILE *fp = fopen(path, "wb");
            if (fp) {
                fwrite(job->samples, sizeof(float complex), job->n_samples, fp);
                fclose(fp);
                output_printf("  dumped %s\n", path);
            }
        }
        char header[96];
        snprintf(header, sizeof header,
                 "  --- SGB frame decoded (z=%.1f, PRN=%s) ---\n",
                 z, despread_prn_mode_name(prn_mode));
        decode_2g_set_frame_mode(prn_mode == DESPREAD_PRN_SELF_TEST);
        char *body = capture_decode(header, decode_beacon_ex, bits,
                                    DSSS_PAYLOAD_BITS + DSSS_PARITY_BITS,
                                    &rx.result);
        clock_gettime(CLOCK_REALTIME, &rx.decoded_at);
        double freq_mhz = (s->center_hz + job->offset_hz) / 1e6;
        pthread_mutex_lock(&alert_lock);
        if (scan_alert_decide(&rx.result, freq_mhz, scan_alert_test_mode() != 0) && body)
            scan_alert_send_ex("SGB", freq_mhz, job->snr_db, bits,
                               DSSS_PAYLOAD_BITS + DSSS_PARITY_BITS, body,
                               rx.result.hex_id);
        pthread_mutex_unlock(&alert_lock);
        free(body);
    } else {
        output_printf("  SGB burst — decode failed (z=%.1f)\n", z);
        if (getenv("DUMP_FAIL")) {
            time_t now = time(NULL);
            struct tm tmv;
            localtime_r(&now, &tmv);
            char path[128];
            snprintf(path, sizeof path, "burst_sgb_%02d%02d%02d_%.0fHz.cf32",
                     tmv.tm_hour, tmv.tm_min, tmv.tm_sec, job->offset_hz);
            FILE *fp = fopen(path, "wb");
            if (fp) {
                fwrite(job->samples, sizeof(float complex), job->n_samples, fp);
                fclose(fp);
                output_printf("  dumped %s\n", path);
            }
        }
    }
    output_printf("\n");
    json_out_reception(&rx, rx.result.valid
                       ? scan_alert_exclusion_name(scan_alert_exclusion(&rx.result))
                       : NULL);
}

static void queue_fgb(scanner_t *s, uint64_t start, uint64_t len,
                      double offset_hz, double snr_db) {
    uint64_t head = (uint64_t)(0.05 * s->samp_rate);
    uint64_t tail = (uint64_t)(0.10 * s->samp_rate);
    if (head > start) head = start;
    uint64_t ext_start = start - head;
    uint64_t ext_len = head + len + tail;

    struct timespec at_wr;
    pthread_mutex_lock(&lock);
    uint64_t wr = s->wr;
    clock_gettime(CLOCK_REALTIME, &at_wr);
    pthread_mutex_unlock(&lock);
    if (ring_lost(ext_start, wr)) {
        DWARN("WARNING: FGB window overwritten\n");
        return;
    }
    if (ext_start + ext_len > wr) ext_len = wr - ext_start;
    if (!decode_has_room(s, SCANNER_DECODE_FGB)) return;

    float complex *win = malloc((size_t)ext_len * sizeof(float complex));
    if (!win) { DWARN("WARNING: FGB alloc failed\n"); return; }

    for (uint64_t i = 0; i < ext_len; i++)
        win[i] = s->ring[(ext_start + i) & SCANNER_RING_MASK];

    scanner_decode_job_t job = {
        .samples = win,
        .n_samples = (size_t)ext_len,
        .head_samples = (long)head,
        .offset_hz = offset_hz,
        .snr_db = snr_db,
    };
    stamp_job(s, &job, start, wr, &at_wr);
    decode_enqueue(s, SCANNER_DECODE_FGB, &job);
}

/* decode_1g only sees corrected bits: restore what the demodulator sliced,
 * in the polarity it settled on, and its BCH repair counts. */
static void fgb_fill_repairs(dec406_reception_t *rx) {
    dec406_result_t *r = &rx->result;
    int n = 0;
    for (int i = 0; i < r->n_bits; i++) {
        r->received[i] = (rx->fgb.sliced[i] ^ rx->fgb.polarity_flipped) & 1;
        n += (r->received[i] != r->corrected[i]);
    }
    r->corrected_bits = n;
    r->bch1_corrected = rx->fgb.bch1_corrected;
    r->bch2_corrected = rx->fgb.bch2_corrected;
}


/* FGB IQ recording, enabled by DEC406_FGB_IQ_DIR: bursts that are not
 * orbitography frames, and the first frame of each Hex ID, at most
 * FGB_IQ_PER_DAY per Hex ID and UTC day, are written as SigMF ci16 at about
 * 51.2 kS/s, carrier wiped off to 0 Hz. Only the FGB decode worker calls this. */
#define FGB_IQ_OUT_RATE 51200.0
#define FGB_IQ_SEEN_MAX 1024
#define FGB_IQ_PER_DAY 10

static struct { char hex[24]; long day; int n; } fgb_iq_seen[FGB_IQ_SEEN_MAX];
static int fgb_iq_nseen;

static int fgb_iq_wanted(const dec406_result_t *r, time_t t) {
    long day = (long)(t / 86400);
    int i;
    for (i = 0; i < fgb_iq_nseen; i++)
        if (strcmp(fgb_iq_seen[i].hex, r->hex_id) == 0) break;
    if (i == fgb_iq_nseen) {
        if (fgb_iq_nseen == FGB_IQ_SEEN_MAX) return 0;
        fgb_iq_nseen++;
        snprintf(fgb_iq_seen[i].hex, sizeof fgb_iq_seen[i].hex, "%s", r->hex_id);
        fgb_iq_seen[i].day = day;
        fgb_iq_seen[i].n = 1;
        return 1;
    }
    if (r->orbitography) return 0;
    if (fgb_iq_seen[i].day != day) {
        fgb_iq_seen[i].day = day;
        fgb_iq_seen[i].n = 0;
    }
    if (fgb_iq_seen[i].n >= FGB_IQ_PER_DAY) return 0;
    fgb_iq_seen[i].n++;
    return 1;
}

static void fgb_iq_record(scanner_t *s, const scanner_decode_job_t *job,
                          const dec406_reception_t *rx, const char *dir) {
    int decim = (int)lround((double)s->samp_rate / FGB_IQ_OUT_RATE);
    if (decim < 1) decim = 1;
    double out_rate = (double)s->samp_rate / decim;
    int ntaps = 4 * decim + 1, half = ntaps / 2;
    size_t nout = job->n_samples / (size_t)decim;
    float *h = malloc((size_t)ntaps * sizeof *h);
    float complex *y = malloc((nout ? nout : 1) * sizeof *y);
    int16_t *iq = malloc((nout ? nout : 1) * 2 * sizeof *iq);
    if (!h || !y || !iq || nout == 0) goto out;

    double fc = 0.4 / decim, hsum = 0.0;      /* cycles per input sample */
    for (int k = 0; k < ntaps; k++) {
        int m = k - half;
        double sinc = m ? sin(2.0 * M_PI * fc * m) / (M_PI * m) : 2.0 * fc;
        h[k] = (float)(sinc * (0.54 - 0.46 * cos(2.0 * M_PI * k / (ntaps - 1))));
        hsum += h[k];
    }
    float peak = 1e-12f;
    for (size_t o = 0; o < nout; o++) {
        long c = (long)o * decim;
        float complex acc = 0.0f;
        for (int k = 0; k < ntaps; k++) {
            long i = c + k - half;
            if (i >= 0 && i < (long)job->n_samples) acc += h[k] * job->samples[i];
        }
        y[o] = acc / (float)hsum;
        float a = fmaxf(fabsf(crealf(y[o])), fabsf(cimagf(y[o])));
        if (a > peak) peak = a;
    }
    float scale = 30000.0f / peak;
    for (size_t o = 0; o < nout; o++) {
        iq[2 * o] = (int16_t)lrintf(crealf(y[o]) * scale);
        iq[2 * o + 1] = (int16_t)lrintf(cimagf(y[o]) * scale);
    }

    struct tm tmv;
    gmtime_r(&job->received_at.tv_sec, &tmv);
    char stamp[32], iso[40], base[512], path[540];
    strftime(stamp, sizeof stamp, "%Y%m%dT%H%M%SZ", &tmv);
    strftime(iso, sizeof iso, "%Y-%m-%dT%H:%M:%S", &tmv);
    const char *hex = rx->result.hex_id[0] ? rx->result.hex_id : "nohex";
    snprintf(base, sizeof base, "%s/fgb_%s_%s_b%lu", dir, stamp, hex,
             (unsigned long)job->burst_id);

    snprintf(path, sizeof path, "%s.sigmf-data", base);
    FILE *fp = fopen(path, "wb");
    if (!fp) { DWARN("WARNING: cannot write %s\n", path); goto out; }
    size_t wrote = fwrite(iq, sizeof *iq, 2 * nout, fp);
    fclose(fp);
    if (wrote != 2 * nout) { DWARN("WARNING: short write %s\n", path); goto out; }

    snprintf(path, sizeof path, "%s.sigmf-meta", base);
    fp = fopen(path, "w");
    if (!fp) { DWARN("WARNING: cannot write %s\n", path); goto out; }
    fprintf(fp,
            "{\n  \"global\": {\n"
            "    \"core:datatype\": \"ci16_le\",\n"
            "    \"core:sample_rate\": %.3f,\n"
            "    \"core:version\": \"1.0.0\",\n"
            "    \"core:recorder\": \"dec406_scan\",\n"
            "    \"core:description\": \"FGB burst, carrier wiped off to 0 Hz, "
            "decimated by %d from %u S/s\"\n  },\n"
            "  \"captures\": [ {\n"
            "    \"core:sample_start\": 0,\n"
            "    \"core:frequency\": %.1f,\n"
            "    \"core:datetime\": \"%s.%03ldZ\"\n  } ],\n"
            "  \"annotations\": [ {\n"
            "    \"core:sample_start\": %ld,\n"
            "    \"core:sample_count\": %zu,\n"
            "    \"core:label\": \"%s\",\n"
            "    \"dec406:burst_id\": %lu,\n"
            "    \"dec406:snr_db\": %.1f,\n"
            "    \"dec406:corrected_hex\": \"%s\"\n  } ]\n}\n",
            out_rate, decim, (unsigned)s->samp_rate,
            s->center_hz + job->offset_hz,
            iso, job->received_at.tv_nsec / 1000000L,
            job->head_samples / decim, nout - (size_t)(job->head_samples / decim),
            hex, (unsigned long)job->burst_id, job->snr_db,
            rx->result.corrected_hex);
    fclose(fp);
    output_printf("  FGB IQ recorded: %s.sigmf-data\n", base);
out:
    free(h); free(y); free(iq);
}

static void decode_fgb_window(scanner_t *s, scanner_decode_job_t *job) {
    wipeoff_window(job->samples, job->n_samples, s->samp_rate, job->offset_hz);

    uint8_t bits[FGB_LONG_BITS];
    int frame_length = 0;
    dec406_reception_t rx;
    init_reception(s, job, &rx);
    int rc = fgb_iq_decode_ex(job->samples, job->n_samples, s->samp_rate,
                              job->head_samples, bits, &frame_length, &rx.fgb);
    dec406_result_init(&rx.result, DEC406_GEN_FGB, 0);
    rx.result.reject = rx.fgb.reject;
    rx.result.bch_valid = rx.fgb.bch_valid;
    rx.result.n_received = rx.fgb.n_sliced;
    memcpy(rx.result.received, rx.fgb.sliced, (size_t)rx.fgb.n_sliced);
    if (rx.fgb.n_sliced)
        dec406_fgb_sync_fill(&rx.result, rx.fgb.bch_valid == 1 && rx.fgb.frame_length
                                         ? rx.fgb.corrected : rx.fgb.sliced);
    if (rx.fgb.bch_valid == 1 && rx.fgb.frame_length) {
        /* also when rejected afterwards (carrier end unreliable) */
        rx.result.n_bits = rx.fgb.frame_length;
        memcpy(rx.result.corrected, rx.fgb.corrected, FGB_LONG_BITS);
        fgb_fill_repairs(&rx);
        for (int k = 0; k < rx.result.n_bits / 4; k++) {
            int nib = 0;
            for (int b = 0; b < 4; b++)
                nib = (nib << 1) | (rx.result.corrected[4 * k + b] & 1);
            rx.result.corrected_hex[k] = "0123456789ABCDEF"[nib];
        }
        rx.result.corrected_hex[rx.result.n_bits / 4] = '\0';
    }
    clock_gettime(CLOCK_REALTIME, &rx.decoded_at);

    if (rc == 0) {
        char *body = capture_decode("", decode_1g_ex, bits, frame_length,
                                    &rx.result);
        fgb_fill_repairs(&rx);
        clock_gettime(CLOCK_REALTIME, &rx.decoded_at);
        double freq_mhz = (s->center_hz + job->offset_hz) / 1e6;
        pthread_mutex_lock(&alert_lock);
        if (scan_alert_decide(&rx.result, freq_mhz, scan_alert_test_mode() == 1) && body)
            scan_alert_send_ex("FGB", freq_mhz, job->snr_db, bits, frame_length,
                               body, rx.result.hex_id);
        pthread_mutex_unlock(&alert_lock);
        free(body);
        const char *iq_dir = getenv("DEC406_FGB_IQ_DIR");
        if (iq_dir && *iq_dir && rx.result.valid && rx.result.hex_id[0] &&
            fgb_iq_wanted(&rx.result, job->received_at.tv_sec))
            fgb_iq_record(s, job, &rx, iq_dir);
    } else if (rc == -2) {
        output_printf("  FGB burst — BCH FAIL\n");
    } else {
        output_printf("  FGB burst — no frame decoded (no sync/burst)\n");
    }
    output_printf("\n");
    json_out_reception(&rx, rx.result.valid
                       ? scan_alert_exclusion_name(scan_alert_exclusion(&rx.result))
                       : NULL);
}

/* Discard everything queued. Caller holds decode_lock. */
static void decode_abandon(scanner_decode_queue_t *q) {
    while (q->count > 0) {
        free(q->jobs[q->head].samples);
        q->head = (q->head + 1u) % q->cap;
        q->count--;
        q->abandoned++;
    }
}

static void *decode_worker_main(void *arg) {
    scanner_decode_queue_t *q = arg;
    scanner_t *s = q->scanner;

    for (;;) {
        pthread_mutex_lock(&s->decode_lock);
        while (s->running && q->count == 0)
            pthread_cond_wait(&q->avail, &s->decode_lock);
        /* At shutdown, finish the quick FGB but not a backlog of SGB. */
        if (!s->running && q->type == SCANNER_DECODE_SGB)
            decode_abandon(q);
        if (q->count == 0) {
            pthread_mutex_unlock(&s->decode_lock);
            break;
        }
        scanner_decode_job_t job = q->jobs[q->head];
        q->head = (q->head + 1u) % q->cap;
        q->count--;
        pthread_mutex_unlock(&s->decode_lock);

        if (q->type == SCANNER_DECODE_SGB)
            decode_sgb_window(s, &job);
        else
            decode_fgb_window(s, &job);
        free(job.samples);
    }

    return NULL;
}

static int measure_burst(scanner_t *s, uint64_t start, uint64_t len,
                         double *freq_off, double *bw_hz) {
    static double spec[SCANNER_FFT_N];
    static float complex win[SCANNER_FFT_N];

    pthread_mutex_lock(&lock);
    uint64_t wr = s->wr;
    pthread_mutex_unlock(&lock);
    if (ring_lost(start, wr)) return 0;

    for (int k = 0; k < SCANNER_FFT_N; k++) spec[k] = 0.0;

    int navg = (int)(len / SCANNER_FFT_N);
    if (navg < 1) navg = 1;
    if (navg > BURST_AVG) navg = BURST_AVG;
    uint64_t span = (len > (uint64_t)SCANNER_FFT_N) ? len - SCANNER_FFT_N : 0;
    uint64_t step = (navg > 1) ? span / (uint64_t)(navg - 1) : 0;

    for (int a = 0; a < navg; a++) {
        uint64_t base = start + (uint64_t)a * step;
        for (int i = 0; i < SCANNER_FFT_N; i++)
            win[i] = s->ring[(base + (uint64_t)i) & SCANNER_RING_MASK] *
                     (float)s->hann[i];
        fft(win, SCANNER_FFT_N);
        for (int k = 0; k < SCANNER_FFT_N; k++) {
            double re = crealf(win[k]), im = cimagf(win[k]);
            spec[k] += re * re + im * im;
        }
    }

    for (int k = 0; k < SCANNER_FFT_N; k++) {
        spec[k] -= (double)navg * s->floor_bin[k];
        if (spec[k] < 0.0) spec[k] = 0.0;
    }

    const double binhz = (double)s->samp_rate / SCANNER_FFT_N;
    double peak = 0.0;
    for (int k = 0; k < SCANNER_FFT_N; k++) {
        int ki = (k <= SCANNER_FFT_N / 2) ? k : k - SCANNER_FFT_N;
        double fa = s->center_hz + ki * binhz;
        if (abs(ki) <= s->dc_guard_bins || fa < s->f1 || fa > s->f2) continue;
        if (spec[k] > peak) peak = spec[k];
    }
    if (peak <= 0.0) return 0;

    double thr = peak * 0.1;
    double sum_p = 0.0, sum_fp = 0.0, min_off = 1e12, max_off = -1e12;
    for (int k = 0; k < SCANNER_FFT_N; k++) {
        int ki = (k <= SCANNER_FFT_N / 2) ? k : k - SCANNER_FFT_N;
        double fa = s->center_hz + ki * binhz;
        if (abs(ki) <= s->dc_guard_bins || fa < s->f1 || fa > s->f2 ||
            spec[k] < thr) continue;
        double f = ki * binhz;
        sum_p += spec[k];
        sum_fp += f * spec[k];
        if (f < min_off) min_off = f;
        if (f > max_off) max_off = f;
    }
    if (sum_p <= 0.0) return 0;

    *freq_off = sum_fp / sum_p;
    *bw_hz = max_off - min_off;
    if (*bw_hz > BURST_BW_MAX) return 0;
    return 1;
}

int scanner_init(scanner_t *s, uint32_t samp_rate, double center_hz,
                 double f1, double f2, int dc_guard_bins) {
    memset(s, 0, sizeof(*s));
    s->samp_rate = samp_rate;
    s->center_hz = center_hz;
    s->f1 = f1;
    s->f2 = f2;
    s->dc_guard_bins = dc_guard_bins;
    s->running = 1;

    s->ring = malloc((size_t)SCANNER_RING_SAMPLES * sizeof(float complex));
    if (!s->ring) return -1;
    memset(s->ring, 0, (size_t)SCANNER_RING_SAMPLES * sizeof(float complex));

    for (int k = 0; k < SCANNER_FFT_N; k++)
        s->hann[k] = 0.5 - 0.5 * cos(2.0 * M_PI * k / (SCANNER_FFT_N - 1));

    if (pthread_mutex_init(&s->decode_lock, NULL) != 0) {
        free(s->ring);
        s->ring = NULL;
        return -1;
    }
    static const unsigned caps[SCANNER_DECODE_TYPES] = {
        [SCANNER_DECODE_FGB] = SCANNER_FGB_QUEUE_CAP,
        [SCANNER_DECODE_SGB] = SCANNER_SGB_QUEUE_CAP,
    };
    for (int i = 0; i < SCANNER_DECODE_TYPES; i++) {
        scanner_decode_queue_t *q = &s->decode_q[i];
        q->scanner = s;
        q->type = (scanner_decode_type_t)i;
        q->cap = caps[i];
        if (pthread_cond_init(&q->avail, NULL) != 0) {
            scanner_free(s);
            return -1;
        }
        if (pthread_create(&q->thread, NULL, decode_worker_main, q) != 0) {
            pthread_cond_destroy(&q->avail);
            scanner_free(s);
            return -1;
        }
        s->decode_threads++;
    }

    return 0;
}

void scanner_free(scanner_t *s) {
    scanner_stop(s);
    for (int i = 0; i < s->decode_threads; i++) {
        scanner_decode_queue_t *q = &s->decode_q[i];
        pthread_join(q->thread, NULL);
        pthread_cond_destroy(&q->avail);
        if (q->abandoned > 0)
            DWARN("stopped with %lu queued %s discarded\n",
                  q->abandoned, decode_type_name(q->type));
    }
    s->decode_threads = 0;
    pthread_mutex_destroy(&s->decode_lock);
    free(s->ring);
    s->ring = NULL;
}

void scanner_push(scanner_t *s, const float complex *samples, size_t n) {
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < n; i++) {
        s->ring[s->wr & SCANNER_RING_MASK] = samples[i];
        s->wr++;
    }
    pthread_cond_signal(&data_avail);
    pthread_mutex_unlock(&lock);
}

void scanner_stop(scanner_t *s) {
    if (!atomic_exchange(&s->running, 0)) return;
    pthread_mutex_lock(&lock);
    pthread_cond_broadcast(&data_avail);
    pthread_mutex_unlock(&lock);
    pthread_mutex_lock(&s->decode_lock);
    for (int i = 0; i < s->decode_threads; i++)
        pthread_cond_broadcast(&s->decode_q[i].avail);
    pthread_mutex_unlock(&s->decode_lock);
}

uint64_t scanner_wait_samples(scanner_t *s, uint64_t rd, uint64_t need) {
    pthread_mutex_lock(&lock);
    while (s->running && (s->wr - rd) < need)
        pthread_cond_wait(&data_avail, &lock);
    uint64_t wr = s->wr;
    pthread_mutex_unlock(&lock);
    return wr;
}

void scanner_process(scanner_t *s) {
    static float complex win[SCANNER_FFT_N];
    static double P[SCANNER_FFT_N];
    static unsigned char hotb[SCANNER_FFT_N];

    const double binhz = (double)s->samp_rate / SCANNER_FFT_N;
    uint64_t rd = 0, frame = 0;
    int state = 0, above = 0, below = 0;
    double cand_off = 0.0, burst_center = 0.0;
    uint64_t cand_start = 0, burst_start = 0;
    double bcenter_sum = 0.0, bsnr = 0.0;
    int bcenter_n = 0;
    time_t last_beat = time(NULL);
    const time_t started = last_beat;

    uint64_t min_burst = (uint64_t)(0.20 * s->samp_rate);
    uint64_t max_burst = (uint64_t)(1.50 * s->samp_rate);

    while (s->running) {
        pthread_mutex_lock(&lock);
        while (s->running && (s->wr - rd) < SCANNER_FFT_N)
            pthread_cond_wait(&data_avail, &lock);
        uint64_t wr = s->wr;
        pthread_mutex_unlock(&lock);
        if (wr - rd < SCANNER_FFT_N) break;

        if (ring_lost(rd, wr)) {
            s->overruns++;
            DWARN("WARNING: ring overrun (%lu)\n", s->overruns);
            rd = wr - SCANNER_RING_SAMPLES / 2;
            state = 0; above = 0;
        }

        uint64_t fstart = rd;
        for (int i = 0; i < SCANNER_FFT_N; i++)
            win[i] = s->ring[(fstart + (uint64_t)i) & SCANNER_RING_MASK] *
                     (float)s->hann[i];
        fft(win, SCANNER_FFT_N);
        for (int k = 0; k < SCANNER_FFT_N; k++) {
            double re = crealf(win[k]), im = cimagf(win[k]);
            P[k] = re * re + im * im;
        }
        rd += SCANNER_FFT_N;
        frame++;
        if (frame == 1)
            for (int k = 0; k < SCANNER_FFT_N; k++) s->floor_bin[k] = P[k];

        static double pref[SCANNER_FFT_N + 1], preff[SCANNER_FFT_N + 1];
        pref[0] = preff[0] = 0.0;
        for (int k = 0; k < SCANNER_FFT_N; k++) {
            pref[k + 1] = pref[k] + P[k];
            preff[k + 1] = preff[k] + s->floor_bin[k];
        }
        for (int k = 0; k < SCANNER_FFT_N; k++) {
            int ki = (k <= SCANNER_FFT_N / 2) ? k : k - SCANNER_FFT_N;
            if (abs(ki) <= s->dc_guard_bins) { hotb[k] = 0; continue; }
            int raw_hot = P[k] > s->floor_bin[k] * DET_FACTOR;
            int lo = k - SMOOTH_W / 2, hi = k + SMOOTH_W / 2;
            if (lo < 0) lo = 0;
            if (hi > SCANNER_FFT_N - 1) hi = SCANNER_FFT_N - 1;
            int smooth_hot = (pref[hi + 1] - pref[lo]) >
                             (preff[hi + 1] - preff[lo]) * SMOOTH_FACTOR;
            hotb[k] = (raw_hot || smooth_hot) ? 1 : 0;
        }
        if (state == 0)
            for (int k = 0; k < SCANNER_FFT_N; k++)
                if (!hotb[k])
                    s->floor_bin[k] += NF_ALPHA * (P[k] - s->floor_bin[k]);

        int best_lo = -1, best_hi = -1;
        double best_pwr = 0.0;
        for (int k = 0; k < SCANNER_FFT_N;) {
            if (!hotb[k]) { k++; continue; }
            int lo = k;
            double pw = 0.0;
            while (k < SCANNER_FFT_N && hotb[k]) { pw += P[k]; k++; }
            int width = (k - 1) - lo + 1;
            double cb = 0.5 * (lo + (k - 1));
            if (cb > SCANNER_FFT_N / 2) cb -= SCANNER_FFT_N;
            double cfreq = s->center_hz + cb * binhz;
            if (width >= MIN_CLUSTER && width <= MAX_CLUSTER && pw > best_pwr &&
                cfreq >= s->f1 && cfreq <= s->f2) {
                best_pwr = pw; best_lo = lo; best_hi = k - 1;
            }
        }

        int have = (best_lo >= 0);
        double off = 0.0;
        if (have) {
            double sw = 0.0, swk = 0.0;
            for (int k = best_lo; k <= best_hi; k++) {
                int ki = (k <= SCANNER_FFT_N / 2) ? k : k - SCANNER_FFT_N;
                sw += P[k]; swk += (double)ki * P[k];
            }
            if (sw > 0.0) off = swk / sw * binhz;
        }

        if (state == 0 && frame > WARMUP_FRAMES) {
            if (have) {
                if (!(above > 0 && fabs(off - cand_off) < CENTER_TOL * binhz)) {
                    above = 0; cand_start = fstart;
                }
                above++; cand_off = off;
                if (above >= ON_FRAMES) {
                    state = 1; burst_start = cand_start; burst_center = cand_off;
                    below = 0; bcenter_sum = 0.0; bcenter_n = 0; bsnr = 0.0;
                }
            } else {
                above = 0;
            }
        }

        if (state == 1) {
            int near = have && fabs(off - burst_center) < CENTER_TOL * binhz;
            if (!near) {
                int cbin = (int)(burst_center / binhz + 0.5);
                if (cbin < 0) cbin += SCANNER_FFT_N;
                int bw_bins = 20;
                double sig = 0.0, fl = 0.0;
                for (int dk = -bw_bins; dk <= bw_bins; dk++) {
                    int k = (cbin + dk + SCANNER_FFT_N) % SCANNER_FFT_N;
                    sig += P[k]; fl += s->floor_bin[k];
                }
                if (fl > 0.0 && sig > fl * 2.0) near = 1;
            }
            if (near) {
                below = 0;
                bcenter_sum += off; bcenter_n++;
                burst_center = bcenter_sum / bcenter_n;
                double fl = 0.0;
                for (int k = best_lo; have && k <= best_hi; k++)
                    fl += s->floor_bin[k];
                if (fl > 0.0) {
                    double snr = 10.0 * log10(best_pwr / fl);
                    if (snr > bsnr) bsnr = snr;
                }
            } else {
                below++;
            }
            uint64_t cur_len = rd - burst_start;
            if (below >= OFF_FRAMES || cur_len > max_burst) {
                uint64_t bend = rd - (uint64_t)below * SCANNER_FFT_N;
                uint64_t blen = bend - burst_start;
                double fmeas, bwmeas;
                if (blen >= min_burst && blen <= max_burst &&
                    measure_burst(s, burst_start, blen, &fmeas, &bwmeas)) {
                    const char *type = (bwmeas > BW_SPLIT_HZ) ? "SGB" : "FGB";
                    double dur_s = (double)blen / s->samp_rate;
                    int is_sgb = (bwmeas > BW_SPLIT_HZ);
                    int dur_ok = is_sgb
                        ? (dur_s >= SGB_DUR_MIN && dur_s <= SGB_DUR_MAX)
                        : (dur_s >= FGB_DUR_MIN && dur_s <= FGB_DUR_MAX);
                    static uint64_t prev_burst_start = 0;
                    double dt = (prev_burst_start && burst_start >= prev_burst_start)
                        ? (double)(burst_start - prev_burst_start) / s->samp_rate
                        : 0.0;
                    prev_burst_start = burst_start;
                    if (!dur_ok) {
                        DIAG("[%s] REJECT %.4f MHz   BW ~%3.0f kHz   %s   "
                             "dur %.2f s (out of range)\n",
                             timestr_ms(), (s->center_hz + fmeas) / 1e6,
                             bwmeas / 1e3, type, dur_s);
                    } else {
                        output_printf("[%s] BURST  %.4f MHz   BW ~%3.0f kHz   %s   "
                                      "SNR %2.0f dB   dur %.2f s   dt %.3f s\n",
                                      timestr_ms(), (s->center_hz + fmeas) / 1e6,
                                      bwmeas / 1e3, type, bsnr, dur_s, dt);
                        if (is_sgb)
                            queue_sgb(s, burst_start, blen, fmeas, bsnr);
                        else
                            queue_fgb(s, burst_start, blen, fmeas, bsnr);
                    }
                }
                state = 0; above = 0;
                for (int k = 0; k < SCANNER_FFT_N; k++)
                    if (hotb[k]) s->floor_bin[k] = P[k];
            }
        }

        time_t now = time(NULL);
        if (now - last_beat >= HEARTBEAT_S) {
            last_beat = now;
            double fl = 0.0;
            for (int k = 0; k < SCANNER_FFT_N; k++) fl += s->floor_bin[k];
            pthread_mutex_lock(&s->decode_lock);
            unsigned long fgb_drops = s->decode_q[SCANNER_DECODE_FGB].drops;
            unsigned long sgb_drops = s->decode_q[SCANNER_DECODE_SGB].drops;
            pthread_mutex_unlock(&s->decode_lock);
            json_status_t st = {
                .uptime_s = difftime(now, started),
                .receiver = s->receiver_name,
                .bursts = s->bursts,
                .overruns = s->overruns,
                .fgb_drops = fgb_drops,
                .sgb_drops = sgb_drops,
                .noise_floor = fl / SCANNER_FFT_N,
            };
            json_out_status(&st);
            DIAG("[%s] monitoring — mean noise floor %.2e, overruns %lu, "
                 "decode drops FGB %lu SGB %lu\n",
                 timestr(now), fl / SCANNER_FFT_N, s->overruns,
                 fgb_drops, sgb_drops);
        }
    }
}
