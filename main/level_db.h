/* The brightness each dark lamp is to come back at, persisted.
 *
 * lighting.c holds these while the coordinator runs. They are stored because a
 * lamp's own level is no substitute after a restart: Warm while off dims a lamp
 * before it switches it off, so a dark lamp holds whatever level that dim had
 * reached. A wired light and a Light Node's lights are not in here: they keep
 * their own.
 *
 * Runtime state, not configuration: a backup leaves it out. */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "device_db.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t ieee[ZBC_IEEE_LEN];
    uint8_t ep;
    uint8_t pct;          /* 1-100 */
} zbc_level_row_t;

/* The NVS key, for a restore, which drops what is stored about other lamps. */
#define LEVEL_DB_NVS_KEY "levels"

/* The stored rows, at most `max`; 0 when there are none. */
size_t    level_db_load(zbc_level_row_t *out, size_t max);
/* Replaces the stored rows. Writes nothing when they are stored already. */
esp_err_t level_db_store(const zbc_level_row_t *rows, size_t n);
esp_err_t level_db_erase(void);

#ifdef __cplusplus
}
#endif
