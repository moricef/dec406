/**
 * @file sgb_recover.c
 * @brief Second-chance SGB decoding for bursts with fading and phase slips.
 *
 * Adapted from SarsatSDR by Frederic BORRY (F4JRX),
 * https://github.com/fredzo/SarsatSDR, used here under the MIT License with
 * the author's permission: tracking loop, retry profiles and polarity
 * reconstruction. The preamble search is specific to dec406.
 */
#include "sgb_recover.h"
#include "dec406.h"
#include "diag_log.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define HALF_CHIPS_PER_SYMBOL 512
#define BURST_HALF_CHIPS (SGB_RECOVER_SYMBOLS * HALF_CHIPS_PER_SYMBOL)
#define PREAMBLE_SYMBOLS 25
#define MAX_BOUNDARIES 24   /* leaves at least 24 exact parity constraints */
#define MAX_FLIPS 12
#define MAX_FADES 12
#define WEAK_BITS 8
#define SEARCH_SECONDS 0.3f

/* ---------------------------------------------------------------- */
/* Polarity reconstruction                                          */
/* ---------------------------------------------------------------- */

typedef struct {
    uint64_t suffix_key[125];   /* parity key of "flip every bit from 2n on" */
    uint8_t  word[250];
    int      have;
} restore_t;

static int cmp_int(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

/* Keep the `keep` best of idx[0..n) by key, ties in index order, then sort
 * them by position. sign +1: smallest keys first, -1: largest first. */
static int keep_best(int *idx, int n, const float *key, float sign, int keep)
{
    for (int i = 1; i < n; i++) {
        int v = idx[i], j = i;
        while (j > 0 && sign * key[v] < sign * key[idx[j - 1]]) {
            idx[j] = idx[j - 1];
            j--;
        }
        idx[j] = v;
    }
    if (n > keep) n = keep;
    qsort(idx, (size_t)n, sizeof(int), cmp_int);
    return n;
}

/* Solve bits + sum(flips) = codeword over GF(2). Returns the number of
 * flipped boundaries written to flips[], 0 when there is no solution. */
static int solve_flips(const restore_t *r, const uint8_t *bits,
                       const int *bound, int nb, int *flips)
{
    uint64_t basis[48] = {0};
    uint32_t flags[48] = {0};
    if (nb < 1 || nb > MAX_BOUNDARIES) return 0;
    for (int n = 0; n < nb; n++) {
        uint64_t v = r->suffix_key[bound[n]];
        uint32_t mask = 1u << n;
        for (int p = 47; p >= 0; p--) {
            if (!(v >> p & 1)) continue;
            if (!basis[p]) { basis[p] = v; flags[p] = mask; break; }
            v ^= basis[p];
            mask ^= flags[p];
        }
        if (!v) return 0;   /* dependent: the solution would not be unique */
    }
    uint64_t v = bch_250_202_parity_key(bits);
    uint32_t sol = 0;
    for (int p = 47; p >= 0; p--) {
        if (!(v >> p & 1)) continue;
        if (!basis[p]) return 0;
        v ^= basis[p];
        sol ^= flags[p];
    }
    int count = 0;
    for (int n = 0; n < nb; n++)
        if (sol >> n & 1) flips[count++] = bound[n];
    return count > MAX_FLIPS ? 0 : count;
}

/* Returns -1 when this hypothesis contradicts an earlier one. */
static int try_boundaries(restore_t *r, const uint8_t *bits,
                          const int *bound, int nb)
{
    int flips[MAX_BOUNDARIES];
    int count = solve_flips(r, bits, bound, nb, flips);
    if (!count) return 0;
    uint8_t w[250];
    memcpy(w, bits, sizeof w);
    for (int f = 0; f < count; f++)
        for (int n = 2 * flips[f]; n < 250; n++) w[n] ^= 1;
    if (r->have && memcmp(r->word, w, sizeof w) != 0) return -1;
    memcpy(r->word, w, sizeof w);
    r->have = 1;
    return 1;
}

static int stress_peaks(const float *s, int *peaks)
{
    int count = 0;
    for (int n = 1; n + 1 < 125; n++) {
        if (s[n] < 1.49f || s[n] <= s[n - 1]) continue;
        int end = n;
        while (end + 1 < 125 && s[end + 1] == s[n]) end++;
        if (end + 1 == 125 || s[end + 1] >= s[n]) { n = end; continue; }
        float left = s[n], right = s[n];
        for (int p = n; p > 0 && s[p - 1] <= s[n]; p--)
            if (s[p - 1] < left) left = s[p - 1];
        for (int p = end + 1; p < 125 && s[p] <= s[n]; p++)
            if (s[p] < right) right = s[p];
        if (s[n] - fmaxf(left, right) >= 0.2f) peaks[count++] = (n + end) / 2;
        n = end;
    }
    return count;
}

int sgb_restore_polarity(sgb_track_t *t)
{
    restore_t r;
    r.have = 0;
    uint8_t suffix[250] = {0};
    for (int n = 124; n >= 0; n--) {
        suffix[2 * n] = suffix[2 * n + 1] = 1;
        r.suffix_key[n] = bch_250_202_parity_key(suffix);
    }

    float amp[125], key[125];
    for (int n = 0; n < 125; n++)
        amp[n] = hypotf(t->rec_i[n + 25], t->rec_q[n + 25]);

    /* 1. Clipped phase-error peaks, with three alignments. */
    int peaks[125], bound[125];
    int np = stress_peaks(t->stress, peaks);
    for (int a = 0; a < 3; a++) {
        static const int shift[3] = { 0, -1, 1 };
        int nb = 0;
        for (int i = 0; i < np; i++) {
            int pos = peaks[i] + shift[a];
            if (pos > 0 && pos < 125) bound[nb++] = pos;
        }
        if (try_boundaries(&r, t->bits, bound, nb) < 0) return 0;
    }

    /* 2. Phase error weighted by the preceding symbol's weakness. */
    if (!r.have) {
        for (int n = 1; n < 125; n++) {
            bound[n - 1] = n;
            key[n] = t->stress[n] /
                fmaxf(1e-6f, hypotf(t->rec_i[n + 24], t->rec_q[n + 24]));
        }
        int nb = keep_best(bound, 124, key, -1.0f, MAX_BOUNDARIES);
        if (try_boundaries(&r, t->bits, bound, nb) < 0) return 0;
    }

    /* 3. Weakest symbol boundaries, alone then with one weak decision. */
    if (!r.have) {
        for (int n = 1; n < 125; n++) {
            bound[n - 1] = n;
            key[n] = fminf(amp[n - 1], amp[n]);
        }
        int nb = keep_best(bound, 124, key, 1.0f, MAX_BOUNDARIES);
        if (try_boundaries(&r, t->bits, bound, nb) < 0) return 0;
        if (!r.have) {
            int weak[250];
            float conf[250];
            for (int n = 0; n < 250; n++) {
                weak[n] = n;
                conf[n] = fabsf(n & 1 ? t->rec_q[n / 2 + 25]
                                      : t->rec_i[n / 2 + 25]);
            }
            int nw = keep_best(weak, 250, conf, 1.0f, WEAK_BITS);
            for (int i = 0; i < nw; i++) {
                uint8_t w[250];
                memcpy(w, t->bits, sizeof w);
                w[weak[i]] ^= 1;
                if (try_boundaries(&r, w, bound, nb) < 0) return 0;
            }
        }
    }

    /* 4. Both sides of the deepest distinct fades. */
    if (!r.have) {
        int minima[125], nm = 0;
        for (int n = 1; n + 1 < 125; n++)
            if (amp[n] < amp[n - 1] && amp[n] <= amp[n + 1]) minima[nm++] = n;
        int n12 = keep_best(minima, nm, amp, 1.0f, MAX_FADES);
        for (int moved = 0; moved <= n12; moved++) {
            int nb = 0;
            for (int i = 0; i < n12; i++) {
                int left = minima[i] - (moved == i + 1);
                if (left > 0 && (nb == 0 || bound[nb - 1] != left))
                    bound[nb++] = left;
                bound[nb++] = minima[i] + 1;
            }
            if (try_boundaries(&r, t->bits, bound, nb) < 0) return 0;
        }
    }

    if (!r.have) return 0;
    memcpy(t->bits, r.word, sizeof t->bits);
    return 1;
}

/* ---------------------------------------------------------------- */
/* Tracking                                                         */
/* ---------------------------------------------------------------- */

typedef struct {
    float phase_gain, filter, freq_gain;
    int quarter;            /* feedback from each quarter symbol alone */
} profile_t;

/* Integrate half chips from sample `start`, undoing the Q advance. */
static int half_chips(const float complex *iq, size_t n, float sps,
                      int q_delay, long start, float complex *out, int count)
{
    double half = 0.5 * (double)sps;
    for (int m = 0; m < count; m++) {
        long a = start + lround((double)m * half);
        long b = start + lround((double)(m + 1) * half);
        float re = 0.0f, im = 0.0f;
        for (long k = a; k < b; k++) {
            if (k >= 0 && k < (long)n) re += __real__ iq[k];
            long q = k - q_delay;
            if (q >= 0 && q < (long)n) im += __imag__ iq[q];
        }
        out[m] = re + im * I;
    }
    return start + lround((double)count * half) <= (long)n;
}

/* Expected signs per half chip; Q lags I by half a chip. */
static int half_chip_refs(despread_prn_mode_t mode, float *ref_i, float *ref_q)
{
    int8_t *prn = (int8_t *)malloc(DESPREAD_PRN_LEN);
    if (!prn) return -1;
    uint32_t seed_i, seed_q;
    despread_prn_seeds(mode, &seed_i, &seed_q);
    despread_gen_prn(seed_i, DESPREAD_PRN_LEN, prn);
    for (int m = 0; m < BURST_HALF_CHIPS; m++)
        ref_i[m] = 2.0f * (float)prn[m / 2] - 1.0f;
    despread_gen_prn(seed_q, DESPREAD_PRN_LEN, prn);
    for (int m = 0; m < BURST_HALF_CHIPS; m++)
        ref_q[m] = m ? 2.0f * (float)prn[(m - 1) / 2] - 1.0f : 0.0f;
    free(prn);
    return 0;
}

static float complex correlate(const float complex *h, const float *ri,
                               const float *rq, int count)
{
    float re = 0.0f, im = 0.0f;
    for (int m = 0; m < count; m++) {
        float a = __real__ h[m], b = __imag__ h[m];
        re += a * ri[m] + b * rq[m];
        im += b * ri[m] - a * rq[m];
    }
    return re + im * I;
}

/* Preamble energy, coherent over one symbol only. */
static float preamble_power(const float complex *h, const float *ri,
                            const float *rq)
{
    float sum = 0.0f;
    for (int s = 0; s < PREAMBLE_SYMBOLS; s++) {
        int o = s * HALF_CHIPS_PER_SYMBOL;
        float complex c = correlate(h + o, ri + o, rq + o,
                                    HALF_CHIPS_PER_SYMBOL);
        sum += __real__ c * __real__ c + __imag__ c * __imag__ c;
    }
    return sum;
}

/* One tracking pass. Returns -1 when the last preamble symbols do not show
 * consistent I and Q signs. */
static int track(const float complex *h, const float *ri, const float *rq,
                 const profile_t *pf, sgb_track_t *t)
{
    float complex c0 = correlate(h, ri, rq, 2 * HALF_CHIPS_PER_SYMBOL);
    float phase = -atan2f(__imag__ c0, __real__ c0) - 0.5f * (float)M_PI;
    float freq = 0.0f, filtered = 0.0f;   /* freq in Hz */
    float polarity = 0.0f, qnum = 0.0f, qden = 0.0f;
    const float rate = 2.0f * 38400.0f;
    int m = 0;

    memset(t->stress, 0, sizeof t->stress);
    for (int s = 0; s < SGB_RECOVER_SYMBOLS; s++) {
        float si = 0.0f, sq = 0.0f;
        for (int q = 0; q < 4; q++) {
            float qi = 0.0f, qq = 0.0f, xi = 0.0f, xq = 0.0f;
            float dphi = 2.0f * (float)M_PI * freq / rate;
            float cr = cosf(phase), ci = sinf(phase);
            float sr = cosf(dphi), sj = sinf(dphi);
            for (int n = 0; n < HALF_CHIPS_PER_SYMBOL / 4; n++, m++) {
                float re = __real__ h[m], im = __imag__ h[m];
                float mr = re * cr - im * ci, mi = re * ci + im * cr;
                float nr = cr * sr - ci * sj;
                ci = cr * sj + ci * sr;
                cr = nr;
                qi -= mi * ri[m];
                qq += mr * rq[m];
                xi += mr * ri[m];
                xq += mi * rq[m];
            }
            phase += dphi * (float)(HALF_CHIPS_PER_SYMBOL / 4);
            si += qi;
            sq += qq;
            float fi = pf->quarter ? qi : si, fq = pf->quarter ? qq : sq;
            if (fi > 0.0f) xi = -xi;
            if (fq > 0.0f) xq = -xq;
            float a = fabsf(fi) + fabsf(fq);
            float e = a > 0.0f ? (xi + xq) * 4.0f / a : 0.0f;
            e = fmaxf(-1.5f, fminf(1.5f, e));
            filtered = (1.0f - pf->filter) * e + pf->filter * filtered;
            freq += filtered * pf->freq_gain;
            phase = remainderf(phase + filtered * pf->phase_gain,
                               2.0f * (float)M_PI);
            if (s >= PREAMBLE_SYMBOLS &&
                fabsf(e) > t->stress[s - PREAMBLE_SYMBOLS])
                t->stress[s - PREAMBLE_SYMBOLS] = fabsf(e);
        }
        t->rec_i[s] = si;
        t->rec_q[s] = sq;
        if (s >= 20 && s < PREAMBLE_SYMBOLS) {
            polarity += si + sq;
            qnum += si * sq;
            qden += fabsf(si) * fabsf(sq);
        }
        if (s == PREAMBLE_SYMBOLS - 1 && (qden <= 0.0f || qnum / qden < 0.85f))
            return -1;
        if (s >= PREAMBLE_SYMBOLS) {
            int b = 2 * (s - PREAMBLE_SYMBOLS);
            t->bits[b]     = (uint8_t)((si <= 0.0f) == (polarity >= 0.0f));
            t->bits[b + 1] = (uint8_t)((sq <= 0.0f) == (polarity >= 0.0f));
        }
    }
    return 0;
}

/* Constant words and an all-zero payload are trivial codewords. */
static int word_is_trivial(const uint8_t *w)
{
    int ones = 0;
    for (int i = 0; i < 250; i++) ones += w[i];
    return ones == 0 || ones == 250 || sgb_payload_is_zero(w);
}

/* Exact codeword as tracked, fully inverted, or after polarity repair. */
static int exact_word(sgb_track_t *t)
{
    for (int inverted = 0; inverted < 2; inverted++) {
        sgb_track_t c = *t;
        if (inverted) for (int n = 0; n < 250; n++) c.bits[n] ^= 1;
        if ((bch_250_202_parity_key(c.bits) == 0 || sgb_restore_polarity(&c))
            && !word_is_trivial(c.bits)) {
            memcpy(t->bits, c.bits, sizeof t->bits);
            return 1;
        }
    }
    return 0;
}

int sgb_recover(const float complex *iq, size_t n, float sps, int q_delay,
                long start, despread_prn_mode_t mode, uint8_t *bits_out)
{
    static const profile_t profiles[] = {
        { 0.83f, 0.50f, 3.81f, 0 }, { 0.83f, 0.00f, 3.81f, 0 },
        { 1.60f, 0.25f, 3.81f, 0 }, { 2.00f, 0.25f, 3.81f, 0 },
        { 1.60f, 0.50f, 3.81f, 1 },
        { 0.83f, 0.50f, 1.00f, 0 }, { 0.83f, 0.00f, 1.00f, 0 },
        { 1.60f, 0.25f, 1.00f, 0 }, { 2.00f, 0.25f, 1.00f, 0 },
        { 1.60f, 0.50f, 1.00f, 1 },
    };
    const int n_profiles = (int)(sizeof profiles / sizeof profiles[0]);
    const int pre = PREAMBLE_SYMBOLS * HALF_CHIPS_PER_SYMBOL;
    int search = start < 0 ? (int)(SEARCH_SECONDS * 2.0f * 38400.0f) : 0;
    int rc = -1;

    float *ri = (float *)malloc(BURST_HALF_CHIPS * sizeof(float));
    float *rq = (float *)malloc(BURST_HALF_CHIPS * sizeof(float));
    float complex *h = (float complex *)malloc(
        (size_t)(BURST_HALF_CHIPS + search) * sizeof(float complex));
    if (!ri || !rq || !h || half_chip_refs(mode, ri, rq) != 0) goto done;

    if (search) {
        half_chips(iq, n, sps, q_delay, 0, h, pre + search);
        float best = 0.0f;
        int at = 0;
        for (int m = 0; m < search; m++) {
            float p = preamble_power(h + m, ri, rq);
            if (p > best) { best = p; at = m; }
        }
        start = lround((double)at * 0.5 * (double)sps);
    }

    /* Sub-chip timing: quarter chips over +/-1 chip around the start. */
    int step = (int)(sps / 4.0f);
    long centre = start;
    float best = 0.0f;
    for (int k = -4; k <= 4; k++) {
        half_chips(iq, n, sps, q_delay, centre + (long)k * step, h, pre);
        float p = preamble_power(h, ri, rq);
        if (p > best) { best = p; start = centre + (long)k * step; }
    }

    static const int timing[3] = { 0, 1, -1 };
    for (int k = 0; k < 3 && rc != 0; k++) {
        if (!half_chips(iq, n, sps, q_delay, start + (long)timing[k] * step,
                        h, BURST_HALF_CHIPS))
            continue;
        for (int p = 0; p < n_profiles; p++) {
            sgb_track_t t;
            if (track(h, ri, rq, &profiles[p], &t) != 0 || !exact_word(&t))
                continue;
            DIAG("[sgb_recover] exact codeword: timing %+d/4 chip, "
                 "phase gain %.2f filter %.2f freq gain %.2f%s\n",
                 timing[k], (double)profiles[p].phase_gain,
                 (double)profiles[p].filter, (double)profiles[p].freq_gain,
                 profiles[p].quarter ? " quarter" : "");
            memcpy(bits_out, t.bits, sizeof t.bits);
            rc = 0;
            break;
        }
    }

done:
    free(ri); free(rq); free(h);
    return rc;
}
