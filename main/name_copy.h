/* A name into a field of fixed size, cut between UTF-8 characters. The page counts
 * characters and a field holds bytes, and half a character makes the API's JSON
 * something other parsers refuse. No ESP-IDF, so a host test compiles it. */
#pragma once

#include <stddef.h>
#include <string.h>

/* `cap` is the field's size, not 0. The two may not overlap. */
static inline void zbc_name_copy(char *out, const char *in, size_t cap)
{
    size_t n = strlen(in);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)in[n] & 0xC0) == 0x80) {
            n--;              /* back to the start of the character the cut falls in */
        }
    }
    memcpy(out, in, n);
    out[n] = '\0';
}
