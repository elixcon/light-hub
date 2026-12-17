/* See mremote_db.h. */
#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "nvs.h"

#include "mremote_db.h"
#include "state_rev.h"

static const char *TAG = "mremote_db";

#define MREMOTE_NVS_NAMESPACE "zbc"
#define MREMOTE_NVS_KEY       "mremotes"
#define MREMOTE_BLOB_VERSION  1

typedef struct {
    uint32_t version;
    uint16_t count;
    uint16_t reserved;
} mremote_blob_header_t;

static zbc_mremote_t     s_rows[CONFIG_ZBC_MAX_MATTER_REMOTES];
static SemaphoreHandle_t s_lock;

#define MRDB_LOCK()   xSemaphoreTakeRecursive(s_lock, portMAX_DELAY)
#define MRDB_UNLOCK() xSemaphoreGiveRecursive(s_lock)

static zbc_mremote_t *find_by_id(uint16_t id)
{
    for (int i = 0; i < CONFIG_ZBC_MAX_MATTER_REMOTES; i++) {
        if (s_rows[i].in_use && s_rows[i].id == id) {
            return &s_rows[i];
        }
    }
    return NULL;
}

static zbc_mremote_t *find_by_node(uint64_t node_id)
{
    for (int i = 0; i < CONFIG_ZBC_MAX_MATTER_REMOTES; i++) {
        if (s_rows[i].in_use && s_rows[i].node_id == node_id) {
            return &s_rows[i];
        }
    }
    return NULL;
}

static esp_err_t save_locked(void)
{
    zbc_state_bump();
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(MREMOTE_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }

    size_t used = 0;
    for (int i = 0; i < CONFIG_ZBC_MAX_MATTER_REMOTES; i++) {
        used += s_rows[i].in_use;
    }
    size_t   blob_size = sizeof(mremote_blob_header_t) + used * sizeof(zbc_mremote_t);
    uint8_t *blob      = calloc(1, blob_size);
    if (!blob) {
        nvs_close(nvs);
        return ESP_ERR_NO_MEM;
    }
    mremote_blob_header_t hdr = { .version = MREMOTE_BLOB_VERSION, .count = (uint16_t)used };
    memcpy(blob, &hdr, sizeof(hdr));
    zbc_mremote_t *out = (zbc_mremote_t *)(blob + sizeof(hdr));
    for (int i = 0; i < CONFIG_ZBC_MAX_MATTER_REMOTES; i++) {
        if (s_rows[i].in_use) {
            *out++ = s_rows[i];
        }
    }

    err = nvs_set_blob(nvs, MREMOTE_NVS_KEY, blob, blob_size);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    free(blob);
    nvs_close(nvs);
    return err;
}

bool mremote_db_blob_ok(const void *blob, size_t len)
{
    mremote_blob_header_t hdr;
    if (!blob || len < sizeof(hdr)) {
        return false;
    }
    memcpy(&hdr, blob, sizeof(hdr));
    return hdr.version == MREMOTE_BLOB_VERSION && len == sizeof(hdr) + (size_t)hdr.count * sizeof(zbc_mremote_t);
}

static void load(void)
{
    nvs_handle_t nvs;
    if (nvs_open(MREMOTE_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    size_t    blob_size = 0;
    esp_err_t err       = nvs_get_blob(nvs, MREMOTE_NVS_KEY, NULL, &blob_size);
    if (err != ESP_OK || blob_size < sizeof(mremote_blob_header_t)) {
        nvs_close(nvs);
        return;
    }
    uint8_t *blob = malloc(blob_size);
    if (!blob) {
        nvs_close(nvs);
        return;
    }
    err = nvs_get_blob(nvs, MREMOTE_NVS_KEY, blob, &blob_size);
    nvs_close(nvs);
    if (err != ESP_OK) {
        free(blob);
        return;
    }

    if (!mremote_db_blob_ok(blob, blob_size)) {
        ESP_LOGW(TAG, "Stored Matter remotes are from an incompatible build, discarding");
        free(blob);
        return;
    }
    mremote_blob_header_t hdr;
    memcpy(&hdr, blob, sizeof(hdr));
    const zbc_mremote_t *in = (const zbc_mremote_t *)(blob + sizeof(hdr));
    int loaded = 0;
    for (int i = 0; i < hdr.count && loaded < CONFIG_ZBC_MAX_MATTER_REMOTES; i++) {
        s_rows[loaded]        = in[i];
        s_rows[loaded].in_use = true;
        if (s_rows[loaded].ep_count > ZBC_MREMOTE_MAX_EPS) {
            s_rows[loaded].ep_count = ZBC_MREMOTE_MAX_EPS;
        }
        s_rows[loaded].name[sizeof(s_rows[loaded].name) - 1]       = '\0';
        s_rows[loaded].vendor[sizeof(s_rows[loaded].vendor) - 1]   = '\0';
        s_rows[loaded].product[sizeof(s_rows[loaded].product) - 1] = '\0';
        for (int e = 0; e < s_rows[loaded].ep_count; e++) {
            s_rows[loaded].eps[e].label[ZBC_MREMOTE_LABEL_LEN - 1] = '\0';
        }
        loaded++;
    }
    free(blob);
    ESP_LOGI(TAG, "Restored %d Matter remote(s) from NVS", loaded);
}

esp_err_t mremote_db_init(void)
{
    if (s_lock) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateRecursiveMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    memset(s_rows, 0, sizeof(s_rows));
    MRDB_LOCK();
    load();
    MRDB_UNLOCK();
    return ESP_OK;
}

esp_err_t mremote_db_put(const zbc_mremote_t *in, uint16_t *out_id)
{
    if (!in || !in->name[0] || in->node_id == 0 || in->ep_count == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    MRDB_LOCK();
    zbc_mremote_t *row = find_by_node(in->node_id);
    if (row) {
        char name[ZBC_MREMOTE_NAME_LEN];
        memcpy(name, row->name, sizeof(name));
        const uint16_t id   = row->id;
        const uint8_t  keep = row->flags & ZBC_MREMOTE_FLAG_THREAD;
        *row = *in;
        row->id     = id;
        row->flags |= keep;
        memcpy(row->name, name, sizeof(name));
    } else {
        uint16_t next = 1;
        for (int i = 0; i < CONFIG_ZBC_MAX_MATTER_REMOTES; i++) {
            if (!s_rows[i].in_use) {
                if (!row) {
                    row = &s_rows[i];
                }
            } else if (s_rows[i].id >= next) {
                next = (uint16_t)(s_rows[i].id + 1);
            }
        }
        if (next == 0) {
            next = 1;
            while (find_by_id(next)) {
                next++;
            }
        }
        if (!row) {
            MRDB_UNLOCK();
            ESP_LOGE(TAG, "Matter remote table full (%d)", CONFIG_ZBC_MAX_MATTER_REMOTES);
            return ESP_ERR_NO_MEM;
        }
        *row    = *in;
        row->id = next;
    }
    if (row->ep_count > ZBC_MREMOTE_MAX_EPS) {
        row->ep_count = ZBC_MREMOTE_MAX_EPS;
    }
    row->in_use       = true;
    row->reserved_pad = 0;
    memset(row->reserved, 0, sizeof(row->reserved));
    if (out_id) {
        *out_id = row->id;
    }
    esp_err_t err = save_locked();
    MRDB_UNLOCK();
    return err;
}

esp_err_t mremote_db_rename(uint16_t id, const char *name)
{
    if (!name || !name[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    MRDB_LOCK();
    zbc_mremote_t *row = find_by_id(id);
    if (!row) {
        MRDB_UNLOCK();
        return ESP_ERR_NOT_FOUND;
    }
    strlcpy(row->name, name, sizeof(row->name));
    esp_err_t err = save_locked();
    MRDB_UNLOCK();
    return err;
}

esp_err_t mremote_db_remove(uint16_t id)
{
    MRDB_LOCK();
    zbc_mremote_t *row = find_by_id(id);
    if (!row) {
        MRDB_UNLOCK();
        return ESP_ERR_NOT_FOUND;
    }
    memset(row, 0, sizeof(*row));
    esp_err_t err = save_locked();
    MRDB_UNLOCK();
    return err;
}

bool mremote_db_get(uint16_t id, zbc_mremote_t *out)
{
    if (!s_lock) {
        return false;
    }
    MRDB_LOCK();
    const zbc_mremote_t *row = find_by_id(id);
    const bool found = row != NULL;
    if (found && out) {
        *out = *row;
    }
    MRDB_UNLOCK();
    return found;
}

uint16_t mremote_db_find_by_node(uint64_t node_id)
{
    if (!s_lock || node_id == 0) {
        return 0;
    }
    MRDB_LOCK();
    const zbc_mremote_t *row = find_by_node(node_id);
    const uint16_t id = row ? row->id : 0;
    MRDB_UNLOCK();
    return id;
}

bool mremote_db_get_by_node(uint64_t node_id, zbc_mremote_t *out)
{
    if (!s_lock || node_id == 0) {
        return false;
    }
    MRDB_LOCK();
    const zbc_mremote_t *row = find_by_node(node_id);
    const bool found = row != NULL;
    if (found && out) {
        *out = *row;
    }
    MRDB_UNLOCK();
    return found;
}

size_t mremote_db_snapshot(zbc_mremote_t *buf, size_t max)
{
    if (!s_lock || !buf || max == 0) {
        return 0;
    }
    MRDB_LOCK();
    size_t n = 0;
    for (int i = 0; i < CONFIG_ZBC_MAX_MATTER_REMOTES && n < max; i++) {
        if (s_rows[i].in_use) {
            buf[n++] = s_rows[i];
        }
    }
    MRDB_UNLOCK();
    return n;
}

size_t mremote_db_count(void)
{
    if (!s_lock) {
        return 0;
    }
    MRDB_LOCK();
    size_t n = 0;
    for (int i = 0; i < CONFIG_ZBC_MAX_MATTER_REMOTES; i++) {
        n += s_rows[i].in_use;
    }
    MRDB_UNLOCK();
    return n;
}

esp_err_t mremote_db_erase(void)
{
    if (!s_lock) {
        return ESP_OK;
    }
    MRDB_LOCK();
    memset(s_rows, 0, sizeof(s_rows));
    esp_err_t err = save_locked();
    MRDB_UNLOCK();
    return err;
}

void mremote_db_mark_thread(uint64_t node_id)
{
    if (!s_lock || node_id == 0) {
        return;
    }
    MRDB_LOCK();
    zbc_mremote_t *row = find_by_node(node_id);
    if (row && !(row->flags & ZBC_MREMOTE_FLAG_THREAD)) {
        row->flags |= ZBC_MREMOTE_FLAG_THREAD;
        (void)save_locked();
    }
    MRDB_UNLOCK();
}
