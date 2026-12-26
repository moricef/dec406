/* dec406_result.h — structured decode results.
 *
 * dec406_result_t describes one frame as the decoder saw it, independent of
 * any radio reception (it is filled the same way by dec406_hex).
 * dec406_reception_t wraps it with what the receiver knows about the burst. */
#ifndef DEC406_RESULT_H
#define DEC406_RESULT_H

#include <stdint.h>
#include <time.h>

typedef enum {
    DEC406_GEN_UNKNOWN = 0,
    DEC406_GEN_FGB = 1,
    DEC406_GEN_SGB = 2
} dec406_generation_t;

typedef enum {
    DEC406_REJECT_NONE = 0,
    DEC406_REJECT_NO_SYNC,        /* no bit sync or no SGB preamble */
    DEC406_REJECT_FRAME_SYNC,     /* FGB frame sync score below threshold */
    DEC406_REJECT_BCH1,           /* FGB BCH-1 not correctable */
    DEC406_REJECT_BCH2,           /* FGB BCH-2 not correctable */
    DEC406_REJECT_SYNC_PATTERN,   /* FGB frame sync pattern wrong */
    DEC406_REJECT_UNKNOWN_MID,    /* FGB country code not assigned */
    DEC406_REJECT_CW_UNRELIABLE,  /* FGB BCH valid but carrier end unreliable */
    DEC406_REJECT_BCH,            /* SGB BCH(250,202) not correctable */
    DEC406_REJECT_DEGENERATE,     /* SGB constant or all-zero corrected codeword */
    DEC406_REJECT_NOT_EVALUATED   /* nothing decoded (bad length, no bits) */
} dec406_reject_t;

#define DEC406_BCH_NOT_EVALUATED (-1)

typedef enum {
    DEC406_CONF_CLEAN = 0,
    DEC406_CONF_DOUBTFUL          /* SGB accepted with 5 or 6 corrected bits */
} dec406_confidence_t;

#define DEC406_MAX_BITS 250

typedef struct {
    dec406_generation_t generation;
    int valid;                    /* accepted by the decoder */
    int bch_valid;                /* 1 valid, 0 invalid, DEC406_BCH_NOT_EVALUATED */
    dec406_reject_t reject;
    int n_bits;                   /* frame length 112, 144 or 250; 0 if unknown */
    int n_received;               /* bits available in received[] */

    uint8_t received[DEC406_MAX_BITS];   /* bits as sliced, before correction */
    uint8_t corrected[DEC406_MAX_BITS];  /* bits after BCH correction */
    char corrected_hex[64];       /* FGB: n_bits/4 digits; SGB: 63-digit T.018 form */

    int bch1_corrected;           /* FGB */
    int bch2_corrected;           /* FGB, -1 when the frame has no BCH-2 */
    int corrected_bits;           /* total bits changed by the BCH */
    dec406_confidence_t confidence;

    char hex_id[24];              /* FGB 15 hex, SGB 23 hex */
    char checksum[6];             /* C/S G.005 registration checksum, "" if none */
    uint16_t country;
    const char *country_name;
    int protocol;                 /* FGB protocol code, -1 for SGB */
    const char *protocol_name;    /* FGB only */
    int beacon_type;              /* SGB beacon type field, -1 for FGB */
    const char *beacon_type_name; /* SGB only */
    char identification[64];

    int self_test;                /* FGB self-test frame sync, SGB self-test PRN */
    int frame_sync;               /* FGB bits 16-24 as received, -1 for SGB */
    int sync_dist_normal;         /* FGB Hamming distance to 000101111 */
    int sync_dist_self_test;      /* FGB Hamming distance to 011010000 */
    int test_protocol;            /* FGB test protocol, SGB T.018 test bit */
    int orbitography;             /* FGB orbitography frame */
    int id_not_available;         /* FGB identification all zero */

    int has_position;             /* a valid position was decoded */
    int position_default;         /* FGB default (no fix) position */
    double lat, lon;              /* composite position when available */
    double base_lat, base_lon;    /* FGB PDF-1 position */

    /* SGB main and rotating fields */
    uint16_t tac;
    uint16_t serial;
    int homing;
    int rls;
    int rotating_field;           /* -1 for FGB */
} dec406_result_t;

typedef enum {
    DEC406_DSSS_NONE = 0,         /* no SGB demodulation result */
    DEC406_DSSS_VALIDATED,        /* BCH valid with at most 4 repairs */
    DEC406_DSSS_DOUBTFUL,         /* only a 5-6 repair candidate was found */
    DEC406_DSSS_FALLBACK,         /* BCH failed: standard-loop bits returned */
    DEC406_DSSS_RECOVERED         /* exact BCH after phase-slip repair */
} dec406_dsss_status_t;

typedef struct {
    dec406_dsss_status_t status;
    int nerr;                     /* BCH repairs of the returned candidate */
    int wide_loop;                /* candidate came from the wide phase loop */
    int timing_offset;            /* boxcar offset in samples */
    float z_score;
    int self_test_prn;
} dec406_dsss_info_t;

typedef struct {
    uint8_t sliced[144];          /* bits before correction and polarity flip */
    int n_sliced;                 /* 144 once bits were sliced, else 0 */
    int polarity_flipped;
    int bch1_corrected;
    int bch2_corrected;           /* -1 when not applicable */
    int bch_valid;                /* 1 valid, 0 invalid, DEC406_BCH_NOT_EVALUATED */
    int frame_length;             /* corrected frame length when bch_valid */
    uint8_t corrected[144];       /* corrected bits when bch_valid */
    dec406_reject_t reject;
} dec406_fgb_info_t;

typedef struct {
    dec406_result_t result;
    uint64_t burst_id;            /* detection counter of this scanner */
    double frequency_hz;
    double snr_db;
    struct timespec received_at;  /* UTC, estimated start of the burst */
    struct timespec decoded_at;   /* UTC, end of decoding */
    dec406_dsss_info_t dsss;      /* SGB only */
    dec406_fgb_info_t fgb;        /* FGB only */
} dec406_reception_t;

/* FGB frame sync (bits 16-24) and its distances to the two patterns. */
static inline void dec406_fgb_sync_fill(dec406_result_t *r, const uint8_t *bits) {
    int v = 0, dn = 0, ds = 0;
    for (int i = 0; i < 9; i++) {
        int b = bits[15 + i] & 1;
        v = (v << 1) | b;
        dn += b != ((0x02F >> (8 - i)) & 1);   /* 000101111 */
        ds += b != ((0x0D0 >> (8 - i)) & 1);   /* 011010000 */
    }
    r->frame_sync = v;
    r->sync_dist_normal = dn;
    r->sync_dist_self_test = ds;
}

static inline void dec406_result_init(dec406_result_t *r,
                                      dec406_generation_t gen, int n_bits) {
    *r = (dec406_result_t){0};
    r->generation = gen;
    r->n_bits = n_bits;
    r->n_received = n_bits;
    r->bch_valid = DEC406_BCH_NOT_EVALUATED;
    r->reject = DEC406_REJECT_NOT_EVALUATED;
    r->bch2_corrected = -1;
    r->protocol = -1;
    r->beacon_type = -1;
    r->rotating_field = -1;
    r->frame_sync = -1;
    r->sync_dist_normal = r->sync_dist_self_test = -1;
}

#endif
