/* Loading the access keys at boot (main/auth.c): what counts as "no keys", which
 * opens the coordinator to everyone, and what as "could not tell", which must
 * not. Never seen on hardware until the one boot it matters on. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int esp_err_t;
#define ESP_OK                        0
#define ESP_ERR_NO_MEM                0x101
#define ESP_ERR_NVS_NOT_INITIALIZED   0x1101
#define ESP_ERR_NVS_NOT_FOUND         0x1102
#define ESP_ERR_NVS_INVALID_STATE     0x110b
#define ESP_ERR_NVS_PART_NOT_FOUND    0x110f
#define NVS_READONLY 0
typedef int nvs_handle_t;

static int errors, warnings;
#define ESP_LOGE(tag, ...) ((void)(tag), (void)snprintf(NULL, 0, __VA_ARGS__), errors++)
#define ESP_LOGW(tag, ...) ((void)(tag), (void)snprintf(NULL, 0, __VA_ARGS__), warnings++)
#define ESP_LOGI(tag, ...) ((void)(tag), (void)snprintf(NULL, 0, __VA_ARGS__))
static const char *esp_err_to_name(esp_err_t e) { (void)e; return "?"; }
static const char *TAG = "test";

#define CONFIG_ZBC_MAX_AUTH_KEYS 4
#define ZBC_AUTH_NAME_LEN 32
#define AUTH_NVS_NAMESPACE "zbc"
#define AUTH_NVS_KEY       "auth"
#define AUTH_BLOB_VERSION  1
typedef struct { uint8_t in_use, kind; uint16_t id; char name[ZBC_AUTH_NAME_LEN]; uint8_t hash[32]; } auth_record_t;
typedef struct { uint32_t version; uint16_t count, reserved; } auth_blob_header_t;
static auth_record_t s_keys[CONFIG_ZBC_MAX_AUTH_KEYS];
static bool          s_unread;

/* The flash: what opening, asking for the size and reading answer. */
static struct { esp_err_t open, size, read; uint8_t blob[512]; size_t len; } flash;
static int open_handles;

static esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h)
{
    (void)ns; (void)mode;
    *h = 1;
    open_handles += flash.open == ESP_OK;
    return flash.open;
}
static void nvs_close(nvs_handle_t h) { (void)h; open_handles--; }
static esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    (void)h; (void)key;
    const esp_err_t err = out ? flash.read : flash.size;
    if (err == ESP_OK) {
        if (out) memcpy(out, flash.blob, flash.len);
        *len = flash.len;
    }
    return err;
}

#include "authload.inc"

static int checks, failures;

static void check(bool ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        printf("\n  FAIL %s", what);
    }
}

static void store(int keys, uint32_t version)
{
    memset(&flash, 0, sizeof(flash));
    memset(s_keys, 0, sizeof(s_keys));
    s_unread = false;
    errors = warnings = 0;
    const auth_blob_header_t hdr = { .version = version, .count = (uint16_t)keys };
    memcpy(flash.blob, &hdr, sizeof(hdr));
    for (int i = 0; i < keys; i++) {
        const auth_record_t r = { .in_use = 1, .id = (uint16_t)(i + 1), .name = "a key" };
        memcpy(flash.blob + sizeof(hdr) + (size_t)i * sizeof(r), &r, sizeof(r));
    }
    flash.len = sizeof(hdr) + (size_t)keys * sizeof(auth_record_t);
}

static int loaded(void)
{
    int n = 0;
    for (int i = 0; i < CONFIG_ZBC_MAX_AUTH_KEYS; i++) n += s_keys[i].in_use;
    return n;
}

int main(void)
{
    store(2, AUTH_BLOB_VERSION);
    load_locked();
    check(loaded() == 2 && !s_unread, "stored keys are loaded");

    /* No keys: a new box, one whose last key was revoked, and the updater on a
     * board whose NVS is another firmware's. */
    const esp_err_t none[] = { ESP_ERR_NVS_NOT_FOUND, ESP_ERR_NVS_NOT_INITIALIZED, ESP_ERR_NVS_PART_NOT_FOUND };
    for (size_t i = 0; i < sizeof(none) / sizeof(none[0]); i++) {
        store(2, AUTH_BLOB_VERSION);
        flash.open = none[i];
        load_locked();
        check(loaded() == 0 && !s_unread && errors == 0, "no table is no keys");
    }
    store(2, AUTH_BLOB_VERSION);
    flash.size = ESP_ERR_NVS_NOT_FOUND;
    load_locked();
    check(loaded() == 0 && !s_unread && errors == 0, "no entry is no keys");

    /* Another build's table: discarded, on purpose and said so. */
    store(2, AUTH_BLOB_VERSION + 1);
    load_locked();
    check(loaded() == 0 && !s_unread && warnings == 1, "an incompatible table is discarded aloud");
    store(0, AUTH_BLOB_VERSION);
    flash.len = 3;
    load_locked();
    check(loaded() == 0 && !s_unread && warnings == 1, "and so is a stub of one");

    /* A fault anywhere on the way: locked, said once, and mended by the next
     * read that works. */
    for (int where = 0; where < 3; where++) {
        store(2, AUTH_BLOB_VERSION);
        esp_err_t *at = where == 0 ? &flash.open : where == 1 ? &flash.size : &flash.read;
        *at = where == 2 ? ESP_ERR_NO_MEM : ESP_ERR_NVS_INVALID_STATE;
        load_locked();
        check(loaded() == 0 && s_unread && errors == 1, "a fault is not an open door");
        load_locked();
        check(s_unread && errors == 1, "and is said once");
        *at = ESP_OK;
        load_locked();
        check(loaded() == 2 && !s_unread, "the keys count again once they can be read");
    }
    check(open_handles == 0, "every handle is closed");

    if (failures) {
        printf("\n%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
