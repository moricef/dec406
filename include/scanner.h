#ifndef SCANNER_H
#define SCANNER_H

#include <complex.h>
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>

#define SCANNER_RING_BITS 24
#define SCANNER_RING_SAMPLES (1u << SCANNER_RING_BITS)
#define SCANNER_RING_MASK (SCANNER_RING_SAMPLES - 1u)
/* The oldest part of the ring is about to be overwritten by scanner_push():
 * never start reading there. Over 0.6 s at 3 MS/s, against a few tens of ms
 * to copy the longest window. */
#define SCANNER_RING_GUARD (SCANNER_RING_SAMPLES / 8u)

#define SCANNER_FFT_N 8192
#define SCANNER_SGB_QUEUE_CAP 16
#define SCANNER_FGB_QUEUE_CAP 4

typedef enum {
    SCANNER_DECODE_FGB = 0,
    SCANNER_DECODE_SGB = 1,
    SCANNER_DECODE_TYPES
} scanner_decode_type_t;

typedef struct {
    float complex *samples;
    size_t n_samples;
    long head_samples;
    double offset_hz;
    double snr_db;
    uint64_t burst_id;
    struct timespec received_at;  /* UTC, estimated start of the burst */
} scanner_decode_job_t;

struct scanner;

/* One bounded FIFO and one worker thread per beacon generation: a failing SGB
 * takes seconds to decode and must not hold up or evict an FGB. */
typedef struct {
    struct scanner *scanner;
    scanner_decode_type_t type;
    scanner_decode_job_t jobs[SCANNER_SGB_QUEUE_CAP];
    unsigned cap;
    unsigned head;
    unsigned count;
    unsigned long drops;      /* lost because the queue was full */
    unsigned long abandoned;  /* discarded on purpose at shutdown */
    pthread_cond_t avail;
    pthread_t thread;
} scanner_decode_queue_t;

typedef struct scanner {
    float complex *ring;
    uint64_t wr;
    uint32_t samp_rate;
    double center_hz;
    double f1, f2;
    int dc_guard_bins;
    double hann[SCANNER_FFT_N];
    double floor_bin[SCANNER_FFT_N];
    unsigned long overruns;
    uint64_t bursts;              /* bursts queued for decoding */
    const char *receiver_name;    /* for status events, may be NULL */
    atomic_int running;
    pthread_mutex_t decode_lock;  /* guards every field of decode_q */
    scanner_decode_queue_t decode_q[SCANNER_DECODE_TYPES];
    int decode_threads;           /* workers started, in decode_q order */
} scanner_t;

int scanner_init(scanner_t *s, uint32_t samp_rate, double center_hz,
                 double f1, double f2, int dc_guard_bins);
void scanner_free(scanner_t *s);

void scanner_push(scanner_t *s, const float complex *samples, size_t n);

void scanner_process(scanner_t *s);

/* Safe to call from any thread, and more than once, until scanner_free().
 * Queued FGB are still decoded; queued SGB are discarded. */
void scanner_stop(scanner_t *s);

/* Block until at least `need` samples are available past `rd`, then return the
 * current write pointer. Lets an external consumer (e.g. the ring recorder)
 * read s->ring without duplicating the internal sync. Returns wr, which may be
 * < rd+need if the scanner was stopped. */
uint64_t scanner_wait_samples(scanner_t *s, uint64_t rd, uint64_t need);

#endif
