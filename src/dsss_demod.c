/**
 * @file dsss_demod.c
 * @brief DSSS OQPSK receive chain — feedforward carrier acquisition, no
 *        sample-rate tracking loop (rewrite of 2026-05-22).
 *
 * No sample-rate tracking loop. The chain relies on:
 *   - freq_acq_fft_corr for carrier acquisition to ~1 Hz precision,
 *   - despread_sync for 4-phase Costas resolution via magnitude correlation,
 *   - despread_bits for residual frequency tracking via per-bit PLL (α=0.04, β=0.01).
 *
 * Chain:
 *   ota_buffer
 *     → DC blocker (IIR α=0.001)
 *     → optional acquisition-only low-pass at sample rate
 *     → boxcar decimation to chip rate (un-delayed, for acquisition only)
 *     → freq_acq_fft_corr (chip-rate FFT-correlation)
 *     → NCO wipeoff at sample rate
 *     → OQPSK delay (advance Q by SPS/2 — safe once carrier is wiped)
 *     → boxcar decimation to chip rate (final chip stream)
 *     → despread_burst → 250 bits
 *
 * The OQPSK delay must come AFTER the carrier wipeoff: if applied while
 * the residual carrier still rotates the constellation, the time-shift on
 * Q mixes I and Q contributions and destroys PRN correlation.
 */

#include "dsss_demod.h"
#include "dec406.h"
#include "despread.h"
#include "freq_acq.h"
#include "sgb_recover.h"
#include "diag_log.h"

/* Provided by dec406_v2g.c */
extern int bch_decode_250_202(const uint8_t *msg, uint8_t *out, uint8_t *cw_out);
extern int bch_decode_250_202_nerr(const uint8_t *msg, uint8_t *out,
                                   int *n_errors);

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Minimum confidence from freq_acq_fft_corr to accept the acquisition.
 * Empirically: real OTA locks give 40+, pure-noise picks give 2-4. */
#define ACQ_CONF_MIN 8.0f

/* Normal acquisition is tried first at +/-8 kHz. The wider +/-16 kHz
 * fallback is only needed when the scanner centroid is pulled far from the
 * true SGB carrier; running it for every burst doubles CPU on slow hosts. */
#define ACQ_FAST_RANGE_HZ 8000.0f
#define ACQ_WIDE_RANGE_HZ 16000.0f

/* Acquisition-only low-pass cutoff before chip-rate boxcar decimation.
 * Disabled by default; set ACQ_BANDPASS_HZ=45000 for A/B diagnostics. */
#define ACQ_BANDPASS_HZ 0.0f

typedef struct {
    float b0, b1, b2;
    float a1, a2;
    float z1_i, z2_i;
    float z1_q, z2_q;
} biquad_t;

static void biquad_init_lowpass(biquad_t *bq, float cutoff_hz,
                                float fs, float q)
{
    float k = tanf((float)M_PI * cutoff_hz / fs);
    float k2 = k * k;
    float norm = 1.0f / (1.0f + k / q + k2);

    bq->b0 = k2 * norm;
    bq->b1 = 2.0f * bq->b0;
    bq->b2 = bq->b0;
    bq->a1 = 2.0f * (k2 - 1.0f) * norm;
    bq->a2 = (1.0f - k / q + k2) * norm;
    bq->z1_i = bq->z2_i = 0.0f;
    bq->z1_q = bq->z2_q = 0.0f;
}

static float biquad_process_real(biquad_t *bq, float x,
                                 float *z1, float *z2)
{
    float y = bq->b0 * x + *z1;
    *z1 = bq->b1 * x - bq->a1 * y + *z2;
    *z2 = bq->b2 * x - bq->a2 * y;
    return y;
}

static void acq_lowpass(float complex *samples, size_t n,
                        float cutoff_hz, float fs)
{
    biquad_t s1, s2;
    biquad_init_lowpass(&s1, cutoff_hz, fs, 0.5411961f);
    biquad_init_lowpass(&s2, cutoff_hz, fs, 1.3065630f);

    for (size_t k = 0; k < n; k++) {
        float i = __real__ samples[k];
        float q = __imag__ samples[k];

        i = biquad_process_real(&s1, i, &s1.z1_i, &s1.z2_i);
        q = biquad_process_real(&s1, q, &s1.z1_q, &s1.z2_q);
        i = biquad_process_real(&s2, i, &s2.z1_i, &s2.z2_i);
        q = biquad_process_real(&s2, q, &s2.z1_q, &s2.z2_q);

        samples[k] = i + q * I;
    }
}

typedef int (*fft_corr_fn)(const float complex *, int, float, float, float,
                           int, freq_acq_result_t *);

static int g_long_acquisition = 0;

void dsss_set_long_acquisition(int enable)
{
    g_long_acquisition = enable != 0;
}

/* +/-8 kHz, then the outer bands to +/-16 kHz. Keeps the best result in acq. */
static int acquire_sgb_pass(fft_corr_fn corr, const char *name,
                            const float complex *chips, int n_chips,
                            float chip_rate, int max_lag,
                            float conf_min, freq_acq_result_t *acq)
{
    freq_acq_result_t r;
    int rc = corr(chips, n_chips, chip_rate,
                  -ACQ_FAST_RANGE_HZ, ACQ_FAST_RANGE_HZ, max_lag, &r);
    if (rc == 0 && r.confidence > acq->confidence) *acq = r;
    if (rc == 0 && r.confidence >= conf_min) {
        DIAG("[dsss_demod] %s acquisition accepted in +/-%.0f Hz window\n",
             name, (double)ACQ_FAST_RANGE_HZ);
        return 0;
    }

    DIAG("[dsss_demod] %s acquisition widening to +/-%.0f Hz "
         "(best freq=%.0f Hz conf=%.1f, prn=%s, need >=%.1f)\n",
         name, (double)ACQ_WIDE_RANGE_HZ,
         (double)acq->freq_hz, (double)acq->confidence,
         despread_prn_mode_name(acq->prn_mode),
         (double)conf_min);

    /* Only the two outer bands: the centre has just been searched. */
    const float lo[2] = { -ACQ_WIDE_RANGE_HZ, ACQ_FAST_RANGE_HZ };
    for (int b = 0; b < 2; b++) {
        rc = corr(chips, n_chips, chip_rate, lo[b],
                  lo[b] + ACQ_WIDE_RANGE_HZ - ACQ_FAST_RANGE_HZ,
                  max_lag, &r);
        if (rc != 0) continue;
        if (r.confidence > acq->confidence) *acq = r;
        if (r.confidence >= conf_min) {
            DIAG("[dsss_demod] %s acquisition accepted in +/-%.0f Hz window\n",
                 name, (double)ACQ_WIDE_RANGE_HZ);
            return 0;
        }
    }
    return -1;
}

/* 1024-chip search first; the 4096-chip one only when it fails, so strong
 * bursts cost nothing more and weak satellite bursts still get acquired. */
static int acquire_sgb_prn(const float complex *chips, int n_chips,
                           float chip_rate, int max_lag,
                           float conf_min, freq_acq_result_t *acq)
{
    acq->confidence = -1.0f;
    if (acquire_sgb_pass(freq_acq_fft_corr, "short", chips, n_chips,
                         chip_rate, max_lag, conf_min, acq) == 0)
        return 0;
    if (!g_long_acquisition)
        return -1;
    /* Confidences of the two lengths are not on the same scale. */
    acq->confidence = -1.0f;
    return acquire_sgb_pass(freq_acq_fft_corr_long, "long", chips, n_chips,
                            chip_rate, max_lag, conf_min, acq);
}

/* In-place NCO carrier wipeoff at sample rate. */
static void nco_wipe(float complex *samples, size_t n,
                     float freq_hz, float fs)
{
    float dphi = -2.0f * (float)M_PI * freq_hz / fs;
    float step_r = cosf(dphi), step_i = sinf(dphi);
    float ph_r = 1.0f, ph_i = 0.0f;
    for (size_t k = 0; k < n; k++) {
        float re = __real__ samples[k];
        float im = __imag__ samples[k];
        __real__ samples[k] = re * ph_r - im * ph_i;
        __imag__ samples[k] = re * ph_i + im * ph_r;
        float nr = ph_r * step_r - ph_i * step_i;
        float ni = ph_r * step_i + ph_i * step_r;
        if ((k & 1023u) == 0u) {
            float inv = 1.0f / sqrtf(nr * nr + ni * ni);
            nr *= inv; ni *= inv;
        }
        ph_r = nr; ph_i = ni;
    }
}

/* Boxcar decimation: integrate isps samples per chip, starting at
 * sample offset 'offset' within each chip period. */
static void boxcar_decimate_off(const float complex *in, size_t N,
                                float sps, int offset,
                                float complex *out, size_t n_chips)
{
    int isps = (int)(sps + 0.5f);
    for (size_t k = 0; k < n_chips; k++) {
        float complex acc = 0.0f;
        /* Fractional chip stride: place each chip at round(k*sps)+offset so
         * non-integer samples-per-chip (e.g. 78.125 at 3 MSPS) does not drift
         * across the burst. At an integer sps (64 @ 2.4576 MSPS) this is
         * identical to the old k*isps. */
        size_t base = (size_t)((double)k * sps + (double)offset + 0.5);
        for (int j = 0; j < isps; j++) {
            size_t idx = base + (size_t)j;
            if (idx < N) acc += in[idx];
        }
        out[k] = acc;
    }
}

static void boxcar_decimate(const float complex *in, size_t N,
                            float sps, float complex *out, size_t n_chips)
{
    boxcar_decimate_off(in, N, sps, 0, out, n_chips);
}

/* A despread that locks onto noise (or onto a wrong boxcar offset) often
 * collapses to an all-zero or all-one bit vector. The all-zero codeword is
 * the trivial BCH(250,202) codeword and ALWAYS passes correction with 0
 * errors, so without this guard such a lock is reported as a perfectly
 * decoded beacon (TAC 0, country 0, ...). A real frame is never degenerate,
 * so reject the constant vectors before accepting a BCH "success". */
static int bits_degenerate(const uint8_t *bits, int n)
{
    int ones = 0;
    for (int i = 0; i < n; i++)
        ones += (bits[i] & 1);
    return (ones == 0 || ones == n);
}

int dsss_receive_burst_ex(const float complex *ota_buffer,
                          size_t buffer_length,
                          float sps,
                          float fs,
                          int max_doppler,
                          uint8_t *output_bits,
                          float *z_score,
                          despread_prn_mode_t *prn_mode)
{
    return dsss_receive_burst_info(ota_buffer, buffer_length, sps, fs,
                                   max_doppler, output_bits, z_score,
                                   prn_mode, NULL);
}

int dsss_receive_burst_info(const float complex *ota_buffer,
                            size_t buffer_length,
                            float sps,
                            float fs,
                            int max_doppler,
                            uint8_t *output_bits,
                            float *z_score,
                            despread_prn_mode_t *prn_mode,
                            dec406_dsss_info_t *dinfo)
{
    (void)max_doppler;
    dec406_dsss_info_t scratch;
    if (!dinfo) dinfo = &scratch;
    *dinfo = (dec406_dsss_info_t){ .status = DEC406_DSSS_NONE, .nerr = -1 };

    if (!ota_buffer || !output_bits) return -1;
    if (sps < 4.0f || fs <= 0.0f) return -1;

    float chip_rate = fs / sps;
    if (fabsf(chip_rate - 38400.0f) > 100.0f) {
        DIAG("[dsss_demod] chip rate %.0f Hz out of range\n",
                (double)chip_rate);
        return -1;
    }
    if (buffer_length < (size_t)fs) {
        DIAG("[dsss_demod] buffer too short (%zu < %.0f samples)\n",
                buffer_length, (double)fs);
        return -1;
    }

    int isps = (int)(sps + 0.5f);
    size_t N = buffer_length;
    size_t n_chips = (size_t)((double)N / sps);

    int rc = -1;
    float complex *work = (float complex *)malloc(N * sizeof(float complex));
    float complex *acq_work = NULL;
    float complex *chips = (float complex *)calloc(n_chips, sizeof(float complex));
    if (!work || !chips) {
        DIAG("[dsss_demod] allocation failure\n");
        goto cleanup;
    }

    /* 1. DC blocker — removes IF/USB harmonics that pollute downstream FFTs. */
    memcpy(work, ota_buffer, N * sizeof(float complex));
    {
        float dc_i = 0.0f, dc_q = 0.0f;
        const float alpha = 0.001f;
        for (size_t t = 0; t < N; t++) {
            float r = __real__ work[t], i = __imag__ work[t];
            dc_i += alpha * (r - dc_i);
            dc_q += alpha * (i - dc_q);
            work[t] = (r - dc_i) + (i - dc_q) * I;
        }
    }

    float acq_bandpass_hz = ACQ_BANDPASS_HZ;
    { const char *e = getenv("ACQ_BANDPASS_HZ");
      if (e) acq_bandpass_hz = (float)atof(e); }
    if (acq_bandpass_hz > 0.0f) {
        float nyq = 0.5f * fs;
        if (acq_bandpass_hz >= nyq)
            acq_bandpass_hz = 0.0f;
    }
    if (acq_bandpass_hz > 0.0f) {
        acq_work = (float complex *)malloc(N * sizeof(float complex));
        if (!acq_work) {
            DIAG("[dsss_demod] acquisition filter allocation failure\n");
            goto cleanup;
        }
        memcpy(acq_work, work, N * sizeof(float complex));
        acq_lowpass(acq_work, N, acq_bandpass_hz, fs);
        DIAG("[dsss_demod] acquisition bandpass %.0f Hz\n",
             (double)acq_bandpass_hz);
    }

    /* 2. Coarse acquisition: boxcar to chip rate on the un-delayed,
     *    still-rotating signal. fft-corr internally rotates the chips at
     *    each test frequency to find the best (freq, lag, phase). */
    boxcar_decimate(acq_work ? acq_work : work, N, sps, chips, n_chips);

    /* Cap n_chips at 12000 for acquisition: empirically (see archive
     * dsss_demod_20260522.c) freq_acq_fft_corr's last_lag = n_chips -
     * FFTC_COARSE_L grows with input, and at OTA SNR (10-13 dB) random
     * peaks at high lags beat the true preamble peak (typically lag
     * 600-1900 from historical locks). The 12000 cap matches the
     * 2026-05-19 working version that decoded the Toulouse CNES SGB.
     * Despread below still receives the full chip stream.
     *
     * n_chips_acq stays at 12000 so the fine-frequency stage (which needs
     * preamble_lag + FFTC_PRN_LEN ~= 11800 chips) still works, but the
     * COARSE chip-lag search is restricted to ACQ_MAX_LAG: the preamble can
     * only sit inside the burst window's pre-roll (decode_sgb prepends
     * ~0.2 s = 7680 chips of head), so anything beyond that is post-preamble
     * data or noise. Real OTA failures showed the coarse search latching
     * onto spurious peaks at lag 9000-11000 (conf ~2) while the true
     * preamble peak sits at ~6000-7680; capping the lag forces the search
     * back onto the real peak and raises confidence. */
    int n_chips_acq = (n_chips > 12000) ? 12000 : (int)n_chips;
    /* 0.21 s of pre-roll worth of chips + margin (decode_sgb head = 0.20 s). */
    int acq_max_lag = (int)(0.21f * chip_rate);
    if (acq_max_lag > n_chips_acq - 1024)
        acq_max_lag = n_chips_acq - 1024;

    float acq_conf_min = ACQ_CONF_MIN;
    { const char *e = getenv("ACQ_CONF_MIN");
      if (e) acq_conf_min = (float)atof(e); }

    freq_acq_result_t acq;
    memset(&acq, 0, sizeof(acq));
    acq.prn_mode = DESPREAD_PRN_NORMAL;
    if (acquire_sgb_prn(chips, n_chips_acq, chip_rate,
                        acq_max_lag, acq_conf_min, &acq) != 0) {
        DIAG("[dsss_demod] acquisition rejected "
             "(freq=%.0f Hz conf=%.1f, prn=%s, need >=%.1f)\n",
             (double)acq.freq_hz, (double)acq.confidence,
             despread_prn_mode_name(acq.prn_mode),
             (double)acq_conf_min);
        goto cleanup;
    }
    if (prn_mode)
        *prn_mode = acq.prn_mode;
    dinfo->self_test_prn = (acq.prn_mode == DESPREAD_PRN_SELF_TEST);
    DIAG("[dsss_demod] selected SGB PRN %s\n",
         despread_prn_mode_name(acq.prn_mode));

    /* 3a. Frequency refinement against despread_sync's narrow preamble response.
     * freq_acq maximises its own correlation, whose optimum sits 5-7 Hz off
     * despread_sync's. The preamble response is sharp (~+/-10 Hz to half-max,
     * zero beyond +/-15 Hz), so that offset can collapse sync (z=0) even with
     * high freq_acq confidence. The refinement must mirror the real despread
     * path (wipeoff + OQPSK + decimate), so process the buffer once at
     * acq.freq, then probe +/-15 Hz by chip-rate derotation (the OQPSK-phase
     * error across that span is ~1e-3 rad, negligible). */
    {
        float complex *tmp = (float complex *)malloc(N * sizeof(float complex));
        float complex *c0   = (float complex *)malloc(n_chips * sizeof(float complex));
        float complex *dr   = (float complex *)malloc(n_chips * sizeof(float complex));
        if (tmp && c0 && dr) {
            memcpy(tmp, work, N * sizeof(float complex));
            nco_wipe(tmp, N, acq.freq_hz, fs);
            if (getenv("NO_OQPSK") == NULL) {
                int delay = isps / 2;
                for (size_t t = 0; t < N; t++) {
                    float r = __real__ tmp[t];
                    float q = (t + (size_t)delay < N)
                                ? __imag__ tmp[t + (size_t)delay] : 0.0f;
                    tmp[t] = r + q * I;
                }
            }
            boxcar_decimate(tmp, N, sps, c0, n_chips);

            float best_f = acq.freq_hz, best_z = -1.0f;
            for (int df = -15; df <= 15; df += 5) {
                float dphi = -2.0f * (float)M_PI * (float)df / chip_rate;
                float pr = 1.0f, pi = 0.0f;
                float sr = cosf(dphi), si = sinf(dphi);
                for (size_t k = 0; k < n_chips; k++) {
                    float re = __real__ c0[k], im = __imag__ c0[k];
                    dr[k] = (re * pr - im * pi) + (re * pi + im * pr) * I;
                    float nr = pr * sr - pi * si, ni = pr * si + pi * sr;
                    pr = nr; pi = ni;
                }
                despread_sync_t s;
                despread_sync_mode(dr, (int)n_chips, acq.prn_mode, &s);
                if (s.z_comb > best_z) { best_z = s.z_comb;
                                         best_f = acq.freq_hz + (float)df; }
            }
            if (best_f != acq.freq_hz)
                DIAG("[dsss_demod] freq refined %.0f -> %.0f Hz (z=%.1f)\n",
                     (double)acq.freq_hz, (double)best_f, (double)best_z);
            acq.freq_hz = best_f;
        }
        free(tmp); free(c0); free(dr);
    }

    /* 3. NCO carrier wipeoff at sample rate on the full-rate buffer. */
    nco_wipe(work, N, acq.freq_hz, fs);

    /* 4. OQPSK delay: advance Q by SPS/2 (safe now that the carrier is wiped).
     * Diagnostic toggle NO_OQPSK=1 bypasses this to test whether the fixed
     * half-chip shift mismatches the burst's sub-chip phase. */
    if (getenv("NO_OQPSK") == NULL) {
        int delay = isps / 2;
        for (size_t t = 0; t < N; t++) {
            float r = __real__ work[t];
            float q = (t + (size_t)delay < N)
                        ? __imag__ work[t + (size_t)delay]
                        : 0.0f;
            work[t] = r + q * I;
        }
    }

    /* Try every timing with the standard loop before widening it. The
     * preamble fit resets the initial phase and frequency before bit 0,
     * so one phase per timing suffices. Sync is independent of loop gain. */
    {
        enum { N_OFFSETS = 4 };
        const int offsets[N_OFFSETS] = { 0, isps / 4, isps / 2, 3 * isps / 4 };
        const despread_pll_cfg_t wide = DESPREAD_PLL_WIDE;
        despread_sync_t syncs[N_OFFSETS] = {0};
        int synced[N_OFFSETS] = {0};
        uint8_t fallback[DESPREAD_OUTPUT_BITS];
        int have_fallback = 0;
        /* A random word needs at most 6 repairs about once in 1000, so a
         * phase slip can turn into a wrong but BCH-valid frame. Keep such a
         * result aside and use it only if nothing cleaner turns up. */
        uint8_t doubtful[DESPREAD_OUTPUT_BITS];
        float doubtful_z = 0.0f;
        int doubtful_nerr = 0;
        int doubtful_off = 0;

        for (int retry = 0; retry <= 1 && rc != 0; retry++) {
            for (int oi = 0; oi < N_OFFSETS; oi++) {
                if (retry && !synced[oi]) continue;
                size_t count = (size_t)((double)(N - (size_t)offsets[oi]) / sps);
                boxcar_decimate_off(work, N, sps, offsets[oi], chips, count);
                despread_sync_t *sync = &syncs[oi];
                if (!retry) {
                    if (despread_sync_mode(chips, (int)count, acq.prn_mode, sync) != 0)
                        continue;
                    synced[oi] = 1;
                }
                if (despread_bits_mode(chips, (int)count, sync, acq.prn_mode,
                                       retry ? &wide : NULL, NULL, output_bits) != 0)
                    continue;

                /* Keep the original standard-loop bits for BCH-failure
                 * reporting, even if a wide candidate needs >4 repairs. */
                if (!retry && oi == 0) {
                    memcpy(fallback, output_bits, sizeof fallback);
                    have_fallback = 1;
                }

                uint8_t info[DSSS_PAYLOAD_BITS];
                int nerr = -1;
                int brc = bch_decode_250_202_nerr(output_bits, info, &nerr);
                DIAG("[dsss_demod] %sloop offset %d/%d z=%.0f nerr=%d\n",
                     retry ? "wide " : "standard ", offsets[oi], isps,
                     (double)sync->z_comb, nerr);
                if (brc != 0 ||
                    bits_degenerate(output_bits, DESPREAD_OUTPUT_BITS) ||
                    sgb_payload_is_zero(info))
                    continue;
                if (nerr > 4) {
                    if (!retry && (!doubtful_nerr || nerr < doubtful_nerr)) {
                        memcpy(doubtful, output_bits, sizeof doubtful);
                        doubtful_z = sync->z_comb;
                        doubtful_nerr = nerr;
                        doubtful_off = offsets[oi];
                    }
                    continue;
                }

                if (z_score) *z_score = sync->z_comb;
                DIAG("[dsss_demod] BCH validated: boxcar offset %d/%d "
                     "%s loop nerr=%d\n", offsets[oi], isps,
                     retry ? "wide" : "standard", nerr);
                dinfo->status = DEC406_DSSS_VALIDATED;
                dinfo->nerr = nerr;
                dinfo->wide_loop = retry;
                dinfo->timing_offset = offsets[oi];
                dinfo->z_score = sync->z_comb;
                rc = 0;
                break;
            }
        }

        /* Before any 5-6 repair candidate: those can be wrong on a faded
         * burst, whereas the recovery accepts exact codewords only. */
        if (rc != 0) {
            int best = -1;
            for (int oi = 0; oi < N_OFFSETS; oi++)
                if (synced[oi] && (best < 0 || syncs[oi].z_comb > syncs[best].z_comb))
                    best = oi;
            long start = best < 0 ? -1
                : lround((double)syncs[best].off_i * (double)sps) + offsets[best];
            if (sgb_recover(work, N, sps, isps / 2, start, acq.prn_mode,
                            output_bits) == 0) {
                dinfo->status = DEC406_DSSS_RECOVERED;
                dinfo->nerr = 0;
                dinfo->z_score = best < 0 ? 0.0f : syncs[best].z_comb;
                if (z_score) *z_score = dinfo->z_score;
                rc = 0;
            }
        }

        if (rc != 0 && doubtful_nerr) {
            memcpy(output_bits, doubtful, sizeof doubtful);
            if (z_score) *z_score = doubtful_z;
            DIAG("[dsss_demod] BCH validated: standard loop nerr=%d, "
                 "no cleaner result\n", doubtful_nerr);
            dinfo->status = DEC406_DSSS_DOUBTFUL;
            dinfo->nerr = doubtful_nerr;
            dinfo->timing_offset = doubtful_off;
            dinfo->z_score = doubtful_z;
            rc = 0;
        }

        if (rc != 0) {
            DIAG("[dsss_demod] BCH FAIL after standard and wide loops\n");
            if (have_fallback) {
                despread_sync_t sync = syncs[0];
                memcpy(output_bits, fallback, sizeof fallback);
                if (z_score) *z_score = sync.z_comb;
                dinfo->status = DEC406_DSSS_FALLBACK;
                dinfo->z_score = sync.z_comb;
                rc = 0;

                /* E/P/L sub-chip diagnostic on sample-rate buffer.
                 * For each bit, compute boxcar+PRN correlation at
                 * 3 sample offsets: Early (-isps/4), Prompt (0),
                 * Late (+isps/4).  Diagnoses chip timing drift. */
                {
                    static FILE *epl_csv = NULL;
                    static int epl_burst = 0;
                    if (!epl_csv) {
                        epl_csv = fopen("epl_diag.csv", "w");
                        if (epl_csv)
                            fprintf(epl_csv,
                                    "burst,bit,cs_i,E,P,L,pwr\n");
                    }
                    if (epl_csv) {
                        epl_burst++;
                        int8_t *prn_i = (int8_t *)malloc(DESPREAD_PRN_LEN);
                        int8_t *prn_q = (int8_t *)malloc(DESPREAD_PRN_LEN);
                        if (prn_i && prn_q) {
                            uint32_t seed_i, seed_q;
                            despread_prn_seeds(acq.prn_mode,
                                               &seed_i, &seed_q);
                            despread_gen_prn(seed_i, DESPREAD_PRN_LEN, prn_i);
                            despread_gen_prn(seed_q, DESPREAD_PRN_LEN, prn_q);
                            int epl_off[3] = { -isps / 4, 0, isps / 4 };
                            for (int k = 0; k < DESPREAD_TOTAL_BITS; k++) {
                                int cs_i = sync.off_i * isps
                                           + k * DESPREAD_CHIPS_PER_BIT * isps;
                                float epl[3];
                                for (int ei = 0; ei < 3; ei++) {
                                    float acc_re = 0, acc_im = 0;
                                    for (int c = 0; c < DESPREAD_CHIPS_PER_BIT; c++) {
                                        int pidx = k * DESPREAD_CHIPS_PER_BIT + c;
                                        if (pidx >= DESPREAD_PRN_LEN) break;
                                        int base = cs_i + c * isps + epl_off[ei];
                                        float chip_re = 0, chip_im = 0;
                                        for (int s = 0; s < isps; s++) {
                                            int idx = base + s;
                                            if (idx >= 0 && idx < (int)N) {
                                                chip_re += __real__ work[idx];
                                                chip_im += __imag__ work[idx];
                                            }
                                        }
                                        float pi = 2.0f * (float)prn_i[pidx] - 1.0f;
                                        acc_re += chip_re * pi;
                                        acc_im += chip_im * pi;
                                    }
                                    epl[ei] = sqrtf(acc_re * acc_re
                                                    + acc_im * acc_im);
                                }
                                float pwr = 0.0f;
                                for (int c = 0; c < DESPREAD_CHIPS_PER_BIT; c++) {
                                    int base = cs_i + c * isps;
                                    for (int s = 0; s < isps; s++) {
                                        int idx = base + s;
                                        if (idx >= 0 && idx < (int)N) {
                                            float re = __real__ work[idx];
                                            float im = __imag__ work[idx];
                                            pwr += re * re + im * im;
                                        }
                                    }
                                }
                                pwr /= (float)(DESPREAD_CHIPS_PER_BIT * isps);
                                fprintf(epl_csv,
                                        "%d,%d,%d,%.1f,%.1f,%.1f,%.4e\n",
                                        epl_burst, k, cs_i,
                                        (double)epl[0], (double)epl[1],
                                        (double)epl[2], (double)pwr);
                            }
                            fflush(epl_csv);
                        }
                        free(prn_i);
                        free(prn_q);
                    }
                }
            }
        }
        if (rc == 0) {
            char hex[64];
            for (int i = 0; i < 250; i += 4) {
                int nib = 0;
                for (int b = 0; b < 4 && (i+b) < 250; b++)
                    nib |= (output_bits[i+b] & 1) << (3 - b);
                hex[i/4] = "0123456789ABCDEF"[nib];
            }
            hex[63] = '\0';
            DIAG("[dsss_demod] bits250=%s\n", hex);
        }
    }

cleanup:
    free(acq_work);
    free(work);
    free(chips);
    return rc;
}

int dsss_receive_burst(const float complex *ota_buffer,
                       size_t buffer_length,
                       float sps,
                       float fs,
                       int max_doppler,
                       uint8_t *output_bits,
                       float *z_score)
{
    return dsss_receive_burst_ex(ota_buffer, buffer_length, sps, fs,
                                 max_doppler, output_bits, z_score, NULL);
}
