/* See mremote_db.h. */
#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "nvs.h"

#include "mremote_db.h"
#include "matter_switch.h"
#include "name_copy.h"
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

/* On the heap, NULL where there is none: a row is over 500 bytes, and most hubs
 * have no remote at all or one. */
static zbc_mremote_t    *s_rows[CONFIG_ZBC_MAX_MATTER_REMOTES];
static SemaphoreHandle_t s_lock;

#define MRDB_LOCK()   xSemaphoreTakeRecursive(s_lock, portMAX_DELAY)
#define MRDB_UNLOCK() xSemaphoreGiveRecursive(s_lock)

/* >>> host-test region: mremote-channels <<< */

bool mremote_has_channels(const zbc_mremote_t *r)
{
    if (r->ep_count <= ZBC_MREMOTE_CHANNEL_EPS || r->ep_count % ZBC_MREMOTE_CHANNEL_EPS) {
        return false;
    }
    for (int i = 0; i < r->ep_count; i++) {
        const zbc_mswitch_ep_t *e     = &r->eps[i];
        const zbc_mswitch_ep_t *first = &r->eps[i % ZBC_MREMOTE_CHANNEL_EPS];
        const bool              turn  = i % ZBC_MREMOTE_CHANNEL_EPS != 2;
        if (matter_switch_is_scroll(e->feature_map, e->multi_press_max) != turn ||
            e->feature_map != first->feature_map || e->multi_press_max != first->multi_press_max) {
            return false;
        }
    }
    return true;
}

uint16_t mremote_button_ep(const zbc_mremote_t *r, uint16_t ep)
{
    if (!(r->flags & ZBC_MREMOTE_FLAG_ALL_CH) || !mremote_has_channels(r)) {
        return ep;
    }
    for (int i = 0; i < r->ep_count; i++) {
        if (r->eps[i].ep == ep) {
            return r->eps[i % ZBC_MREMOTE_CHANNEL_EPS].ep;
        }
    }
    return ep;
}

/* >>> end host-test region: mremote-channels <<< */

static zbc_mremote_t *find_by_id(uint16_t id)
{
    for (int i = 0; i < CONFIG_ZBC_MAX_MATTER_REMOTES; i++) {
        if (s_rows[i] && s_rows[i]->id == id) {
            return s_rows[i];
        }
    }
    return NULL;
}

static zbc_mremote_t *find_by_node(uint64_t node_id)
{
    for (int i = 0; i < CONFIG_ZBC_MAX_MATTER_REMOTES; i++) {
        if (s_rows[i] && s_rows[i]->node_id == node_id) {
            return s_rows[i];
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
        used += s_rows[i] != NULL;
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
        if (s_rows[i]) {
            *out++ = *s_rows[i];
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
        zbc_mremote_t *row = malloc(sizeof(*row));
        if (!row) {
            ESP_LOGE(TAG, "No memory for a Matter remote");
            break;
        }
        *row        = in[i];
        row->in_use = true;
        if (row->ep_count > ZBC_MREMOTE_MAX_EPS) {
            row->ep_count = ZBC_MREMOTE_MAX_EPS;
        }
        row->name[sizeof(row->name) - 1]       = '\0';
        row->vendor[sizeof(row->vendor) - 1]   = '\0';
        row->product[sizeof(row->product) - 1] = '\0';
        for (int e = 0; e < row->ep_count; e++) {
            row->eps[e].label[ZBC_MREMOTE_LABEL_LEN - 1] = '\0';
        }
        s_rows[loaded++] = row;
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
        const uint8_t  keep = row->flags & (ZBC_MREMOTE_FLAG_THREAD | ZBC_MREMOTE_FLAG_ALL_CH);
        *row = *in;
        row->id     = id;
        row->flags |= keep;
        memcpy(row->name, name, sizeof(name));
    } else {
        uint16_t        next = 1;
        zbc_mremote_t **slot = NULL;
        for (int i = 0; i < CONFIG_ZBC_MAX_MATTER_REMOTES; i++) {
            if (!s_rows[i]) {
                if (!slot) {
                    slot = &s_rows[i];
                }
            } else if (s_rows[i]->id >= next) {
                next = (uint16_t)(s_rows[i]->id + 1);
            }
        }
        if (next == 0) {
            next = 1;
            while (find_by_id(next)) {
                next++;
            }
        }
        row = slot ? malloc(sizeof(*row)) : NULL;
        if (!row) {
            MRDB_UNLOCK();
            ESP_LOGE(TAG, "%s (%d)", slot ? "No memory for a Matter remote" : "Matter remote table full",
                     CONFIG_ZBC_MAX_MATTER_REMOTES);
            return ESP_ERR_NO_MEM;
        }
        *slot   = row;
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
    zbc_name_copy(row->name, name, sizeof(row->name));
    esp_err_t err = save_locked();
    MRDB_UNLOCK();
    return err;
}

esp_err_t mremote_db_set_all_channels(uint16_t id, bool on)
{
    MRDB_LOCK();
    zbc_mremote_t *row = find_by_id(id);
    esp_err_t      err = ESP_OK;
    if (!row) {
        err = ESP_ERR_NOT_FOUND;
    } else if (!mremote_has_channels(row)) {
        err = ESP_ERR_NOT_SUPPORTED;
    } else if (on != ((row->flags & ZBC_MREMOTE_FLAG_ALL_CH) != 0)) {
        row->flags ^= ZBC_MREMOTE_FLAG_ALL_CH;
        err = save_locked();
    }
    MRDB_UNLOCK();
    return err;
}

esp_err_t mremote_db_remove(uint16_t id)
{
    MRDB_LOCK();
    esp_err_t err = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < CONFIG_ZBC_MAX_MATTER_REMOTES; i++) {
        if (s_rows[i] && s_rows[i]->id == id) {
            free(s_rows[i]);
            s_rows[i] = NULL;
            err       = save_locked();
            break;
        }
    }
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
        if (s_rows[i]) {
            buf[n++] = *s_rows[i];
        }
    }
    MRDB_UNLOCK();
    return n;
}

size_t mremote_db_list_ids(uint16_t *out, size_t max)
{
    if (!s_lock) {
        return 0;
    }
    MRDB_LOCK();
    size_t n = 0;
    for (int i = 0; i < CONFIG_ZBC_MAX_MATTER_REMOTES && n < max; i++) {
        if (s_rows[i]) {
            out[n++] = s_rows[i]->id;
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
        n += s_rows[i] != NULL;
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
    for (int i = 0; i < CONFIG_ZBC_MAX_MATTER_REMOTES; i++) {
        free(s_rows[i]);
        s_rows[i] = NULL;
    }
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
