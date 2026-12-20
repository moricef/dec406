/**
 * @file sgb_recover.h
 * @brief Second-chance SGB decoding for bursts with fading and phase slips.
 *
 * Adapted from SarsatSDR by Frederic BORRY (F4JRX),
 * https://github.com/fredzo/SarsatSDR, used here under the MIT License with
 * the author's permission.
 */
#ifndef SGB_RECOVER_H
#define SGB_RECOVER_H

#include <complex.h>
#include <stddef.h>
#include <stdint.h>
#include "despread.h"

#define SGB_RECOVER_SYMBOLS 150   /* 25 preamble + 125 data symbols (I+Q) */

/* One tracking pass: decisions plus what the polarity search relies on. */
typedef struct {
    uint8_t bits[250];
    float stress[125];                  /* peak |phase error| per data symbol */
    float rec_i[SGB_RECOVER_SYMBOLS];
    float rec_q[SGB_RECOVER_SYMBOLS];
} sgb_track_t;

/**
 * @brief Find the joint I/Q polarity flips that make the word an exact BCH
 *        codeword. Hypotheses come from tracking stress and fades only.
 * @return 1 and the repaired word in t->bits; 0 if none, or if two
 *         hypotheses give different words.
 */
int sgb_restore_polarity(sgb_track_t *t);

/**
 * @brief Retry a burst that failed the normal chain.
 *
 * @param iq       Samples wiped to within a few Hz of the carrier, with Q
 *                 advanced by q_delay samples (dsss_demod working buffer).
 * @param n        Sample count.
 * @param sps      Samples per chip.
 * @param start    Preamble start in samples, or -1 to search for it.
 * @param bits_out 250 bits forming an exact BCH codeword.
 * @return 0 on success, -1 when no exact codeword is found.
 */
int sgb_recover(const float complex *iq, size_t n, float sps, int q_delay,
                long start, despread_prn_mode_t mode, uint8_t *bits_out);

#endif /* SGB_RECOVER_H */
