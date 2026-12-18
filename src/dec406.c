/**********************************

## Licence

 MIT — voir le fichier LICENSE a la racine du depot.

## Auteurs et contributions

- **Code original dec406_v7** : F4EHY (2020)
- **Refactoring et support 2G** : Développement collaboratif (2025)
- **Conformité T.018** : Implémentation complète BCH + MID database

***********************************/


// dec406.c - Main decoder dispatch function
#include "dec406.h"
#include <stdio.h>
#include <stdlib.h>

/**
 * Main beacon decoding dispatcher
 * Routes to appropriate decoder based on frame length
 */
void decode_beacon(const uint8_t *bits, int length) {
    decode_beacon_ex(bits, length, NULL);
}

void decode_beacon_ex(const uint8_t *bits, int length, dec406_result_t *out) {
    if (out) dec406_result_init(out, DEC406_GEN_UNKNOWN, 0);
    if (!bits) {
        fprintf(stderr, "Error: NULL bits array\n");
        return;
    }
    
    switch(length) {
        case FRAME_1G_SHORT:
        case FRAME_1G_LONG:
            printf("Starting 1G decoding (%s frame)...\n", 
                  (length == FRAME_1G_SHORT) ? "short" : "long");
            decode_1g_ex(bits, length, out);
            break;
            
        case FRAME_2G_LENGTH:
            printf("Starting 2G decoding...\n");
            decode_2g_ex(bits, out);
            break;
            
        default:
            fprintf(stderr, "Error: Unsupported frame length: %d bits\n", length);
            fprintf(stderr, "Supported lengths:\n");
            fprintf(stderr, "  - %d bits: 1G short frame\n", FRAME_1G_SHORT);
            fprintf(stderr, "  - %d bits: 1G long frame\n", FRAME_1G_LONG);
            fprintf(stderr, "  - %d bits: 2G frame\n", FRAME_2G_LENGTH);
    }
}
