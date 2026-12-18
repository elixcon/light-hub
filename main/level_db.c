#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"

#include "level_db.h"

static const char *TAG = "level_db";

/* Same namespace as the other tables, its own key and version. */
#define LEVEL_NVS_NAMESPACE "zbc"
#define LEVEL_BLOB_VERSION  1

typedef struct {
    uint16_t        version;
    uint16_t        count;
    zbc_level_row_t rows[];
} level_blob_t;

/* The stored blob, for the caller to free, or NULL when there is none. */
static level_blob_t *read_blob(nvs_handle_t nvs, size_t *len)
{
    *len = 0;
    if (nvs_get_blob(nvs, LEVEL_DB_NVS_KEY, NULL, len) != ESP_OK || *len < sizeof(level_blob_t)) {
        return NULL;
    }
    level_blob_t *blob = malloc(*len);
    if (blob && nvs_get_blob(nvs, LEVEL_DB_NVS_KEY, blob, len) != ESP_OK) {
        free(blob);
        blob = NULL;
    }
    return blob;
}

size_t level_db_load(zbc_level_row_t *out, size_t max)
{
    nvs_handle_t nvs;
    if (nvs_open(LEVEL_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return 0;
    }
    size_t        len;
    level_blob_t *blob = read_blob(nvs, &len);
    nvs_close(nvs);
    if (!blob) {
        return 0;
    }
    size_t n = 0;
    if (blob->version == LEVEL_BLOB_VERSION &&
        len == sizeof(*blob) + blob->count * sizeof(blob->rows[0])) {
        for (size_t i = 0; i < blob->count && n < max; i++) {
            if (blob->rows[i].pct >= 1 && blob->rows[i].pct <= 100) {
                out[n++] = blob->rows[i];
            }
        }
    } else {
        ESP_LOGW(TAG, "Stored levels are from an incompatible build, discarding");
    }
    free(blob);
    return n;
}

esp_err_t level_db_store(const zbc_level_row_t *rows, size_t n)
{
    const size_t  len  = sizeof(level_blob_t) + n * sizeof(rows[0]);
    level_blob_t *blob = malloc(len);
    if (!blob) {
        return ESP_ERR_NO_MEM;
    }
    blob->version = LEVEL_BLOB_VERSION;
    blob->count   = (uint16_t)n;
    memcpy(blob->rows, rows, n * sizeof(rows[0]));

    nvs_handle_t nvs;
    esp_err_t    err = nvs_open(LEVEL_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        /* Compared first: most offs leave every level where it was, and flash
         * wears. Nothing stored and nothing to store is the same thing too. */
        size_t        was_len;
        level_blob_t *was  = read_blob(nvs, &was_len);
        const bool    same = was ? was_len == len && memcmp(was, blob, len) == 0 : n == 0;
        free(was);
        if (!same) {
            err = nvs_set_blob(nvs, LEVEL_DB_NVS_KEY, blob, len);
            if (err == ESP_OK) {
                err = nvs_commit(nvs);
            }
        }
        nvs_close(nvs);
    }
    free(blob);
    return err;
}

esp_err_t level_db_erase(void)
{
    nvs_handle_t nvs;
    esp_err_t    err = nvs_open(LEVEL_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_key(nvs, LEVEL_DB_NVS_KEY);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    } else if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}
