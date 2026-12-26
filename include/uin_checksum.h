/* Five-character beacon registration checksum of a 15 or 23 hex UIN,
 * C/S G.005 Issue 3 Rev. 2, Annex D, Appendix 1. */
#ifndef UIN_CHECKSUM_H
#define UIN_CHECKSUM_H

#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* Writes the checksum in out[6]; returns 0, or -1 (out = "") when uin is not
 * 15 or 23 uppercase or lowercase hex digits. */
static inline int dec406_uin_checksum(const char *uin, char out[6])
{
    out[0] = '\0';
    if (!uin) return -1;
    size_t n = strlen(uin);
    if (n != 15 && n != 23) return -1;
    for (size_t i = 0; i < n; i++)
        if (!isxdigit((unsigned char)uin[i])) return -1;

    long running = 0, modifier = 3803;
    for (size_t i = 0; i + 1 < n; i++) {
        running = (running * modifier + toupper((unsigned char)uin[i])) % 538471;
        modifier = (3911 * modifier) % 3847;
    }
    long value = (running * modifier + toupper((unsigned char)uin[n - 1])) % 1048576;
    snprintf(out, 6, "%05lX", value);
    return 0;
}

#endif
