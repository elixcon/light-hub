/* An IEEE address as the API writes it, on its own because the node has no device
 * table. Declared in device_db.h. */
#include <stdio.h>
#include <string.h>

#include "device_db.h"

void zbc_ieee_to_str(const uint8_t ieee[ZBC_IEEE_LEN], char out[19])
{
    snprintf(out, 19, "0x%02x%02x%02x%02x%02x%02x%02x%02x",
             ieee[0], ieee[1], ieee[2], ieee[3], ieee[4], ieee[5], ieee[6], ieee[7]);
}

bool zbc_str_to_ieee(const char *str, uint8_t out[ZBC_IEEE_LEN])
{
    if (!str) {
        return false;
    }
    if (str[0] == '0' && (str[1] == 'x' || str[1] == 'X')) {
        str += 2;
    }
    if (strlen(str) != ZBC_IEEE_LEN * 2) {
        return false;
    }
    /* Two hex digits a byte and nothing else: strtol would also take a sign or
     * a space, so that "-1" or " a" named a device another spelling names. */
    for (int i = 0; i < ZBC_IEEE_LEN * 2; i++) {
        const char c = str[i];
        const int  v = c >= '0' && c <= '9' ? c - '0'
                     : c >= 'a' && c <= 'f' ? c - 'a' + 10
                     : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) {
            return false;
        }
        out[i / 2] = (uint8_t)(i % 2 ? (out[i / 2] << 4) | v : v);
    }
    return true;
}
