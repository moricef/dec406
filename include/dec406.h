/**********************************

## Licence

 MIT — voir le fichier LICENSE a la racine du depot.

## Auteurs et contributions

- **Code original dec406_v7** : F4EHY (2020)
- **Refactoring et support 2G** : Développement collaboratif (2025)
- **Conformité T.018** : Implémentation complète BCH + MID database

***********************************/


// dec406.h
#ifndef DEC406_H
#define DEC406_H

#include <stdint.h>

#define FRAME_1G_SHORT 112
#define FRAME_1G_LONG 144
#define FRAME_2G_LENGTH 250

#include "dec406_result.h"

void decode_1g(const uint8_t *bits, int length);
/* Same printed output as the plain functions; also fill *out when non-NULL. */
void decode_1g_ex(const uint8_t *bits, int length, dec406_result_t *out);
void decode_2g_ex(const uint8_t *bits, dec406_result_t *out);
void decode_beacon_ex(const uint8_t *bits, int length, dec406_result_t *out);
/* For a systematic BCH code, zero corrected data implies zero parity. */
int sgb_payload_is_zero(const uint8_t *corrected);

/* BCH(250,202) parity of a 250-bit word, linear over GF(2): odd syndromes
 * S1..S11 packed in 48 bits, 0 for an exact codeword. */
uint64_t bch_250_202_parity_key(const uint8_t *bits);
void decode_2g(const uint8_t *bits);
/* Set the self-test mode for the next decode_2g() call, derived from the DSSS
 * PRN mode (self-test beacons use a distinct spreading code). Consumed and
 * reset by decode_2g; paths without PRN info default to Normal. */
void decode_2g_set_frame_mode(int is_self_test);
void decode_beacon(const uint8_t *bits, int length);

#endif
