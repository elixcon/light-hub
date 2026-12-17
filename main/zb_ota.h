/* Firmware for Zigbee devices: streamed on demand through a small ring buffer in
 * RAM, which device may have it, how the transfer is going, and what each device
 * said it runs.
 *
 * A whole image has no place on this chip, neither in flash nor in RAM, and
 * esp-zigbee-lib's built-in OTA server wants one. Here a ring of at most 16 KiB
 * holds the part the device is reading (see zota-ring in zb_ota.c), and each
 * piece of it only until the device is past it (zota-buf). Two sources can feed it:
 *   - HTTP/HTTPS Range requests (primary, `zb_ota_start_url`): the coordinator
 *     pulls some 9 KiB at a time as the device downloads, so images of any size
 *     work, the browser tab can close immediately, and sleepy remotes work
 *     unattended.
 *   - Browser chunk push (`zb_ota_start_push` + `zb_ota_handle_chunk`): used
 *     for local files picked from the user's computer, feeding the same ring on
 *     demand while the tab stays open.
 *
 * Nothing is served without a target. Naming a device admits only that device;
 * every other device that asks is told NO_IMAGE_AVAILABLE.
 *
 * Which task calls what:
 *   HTTP task:   zb_ota_start_url, zb_ota_start_push, zb_ota_handle_chunk,
 *                zb_ota_forget, zb_ota_set_target, zb_ota_hold,
 *                zb_ota_status_json, etc.
 *   Fetch task:  on-demand HTTP/HTTPS Range fetches into the ring.
 *   Zigbee task: zb_ota_note_client, zb_ota_note_attr, zb_ota_wake_heard,
 *                zb_ota_notify_confirmed.
 *   Work task:   zb_ota_note_query, zb_ota_admit, zb_ota_read_block,
 *                zb_ota_note_end, zb_ota_wake_take/sent.
 *   Bridge task: zb_ota_unhold.
 *
 * One lock, s_mux, a spinlock held for a copy of one block at most. This module
 * never takes the Zigbee stack lock and never includes zb_coordinator.h. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"
#include "esp_http_server.h"

#include "device_db.h"
#include "zb_ota_file.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Non-blocking callbacks registered by zb_coordinator.c (posted to work task). */
typedef void (*zb_ota_cb_t)(void);
void zb_ota_set_callbacks(zb_ota_cb_t on_data_ready, zb_ota_cb_t on_url_ready);

/* Call once at startup after device_db_init(). */
esp_err_t zb_ota_init(void);

/* A pairing over Bluetooth and a firmware download each need most of the free
 * heap, so they never run at the same time. zb_ota_hold takes the heap for a
 * pairing: false, and nothing has changed, while an image is being fetched or a
 * device is being sent one. Until zb_ota_unhold every new stream is refused, and
 * a device that asks for its next block is told to wait. */
bool zb_ota_hold(void);
void zb_ota_unhold(void);

/* True when an image header is active and ready to be offered/served. */
bool zb_ota_has_image(void);

/* Optional expected identity checked when probing a URL from the index. */
typedef struct {
    bool     has_manuf;
    uint16_t manuf_code;
    bool     has_type;
    uint16_t image_type;
    bool     has_version;
    uint32_t file_version;
    bool     has_file_size;
    uint32_t file_size;
} zb_ota_expect_t;

/* Starts streaming an image from an HTTP/HTTPS URL (async probe + initial
 * prefetch in zb_ota_fetch_task). `ieee` may be NULL or the one target device
 * (which is auto-notified once the initial probe succeeds). Returns NULL on
 * acceptance, or an error string (reason for 400/409/500). */
const char *zb_ota_start_url(const char *url, const uint8_t *ieee, const zb_ota_expect_t *expect);

/* Starts a browser-pushed local file stream with a raw (already-unwrapped)
 * Zigbee OTA header (`hdr_bytes`, length `hdr_len` in 56..69). `ieee` may be
 * NULL or the target device. Returns NULL on acceptance, or an error string. */
const char *zb_ota_start_push(const uint8_t *hdr_bytes, size_t hdr_len, const uint8_t *ieee, zbc_ota_hdr_t *hdr_out);

/* Receives raw bytes for an active push stream starting at 1 KiB-aligned
 * `offset` and puts them into the ring. Answers the HTTP request. */
esp_err_t zb_ota_handle_chunk(httpd_req_t *req, uint32_t offset);

/* Cancels any active URL fetch/push stream and forgets the image and target.
 * Safe to call at any time (even mid-transfer: client receives ABORT). */
void zb_ota_forget(void);

/* The one device the image is for, or NULL for none. Naming a device starts a
 * fresh transfer record unless that very transfer is still running. */
void zb_ota_set_target(const uint8_t *ieee);
bool zb_ota_target(uint8_t ieee_out[ZBC_IEEE_LEN]);

/* What a device said about its firmware: simple descriptor, Query Next Image
 * Request, or OTA client attributes read at interrogation (0x0002, 0x0007, 0x0008). */
void zb_ota_note_client(uint16_t short_addr, uint8_t ep);
void zb_ota_note_query(uint16_t short_addr, uint8_t ep, const zbc_ota_qni_t *q);
void zb_ota_note_attr(uint16_t short_addr, uint8_t ep, uint16_t attr_id, uint32_t value);

/* Raw ZCL OTA server hooks, called from zb_work_task. */
bool zb_ota_admit(uint16_t short_addr, uint8_t ep, const zbc_ota_qni_t *q, zbc_ota_hdr_t *hdr_out);

typedef enum {
    ZB_OTA_BLK_OK = 0,     /* data copied to `buf`, `*len_out` bytes, `*hdr_out` filled */
    ZB_OTA_BLK_WAIT,       /* bytes not yet in ring; fetch/push kicked, hold or WAIT_FOR_DATA */
    ZB_OTA_BLK_NO_IMAGE,   /* offset past end of image */
    ZB_OTA_BLK_ABORT,      /* not the admitted device, cancelled, or stream failed */
} zb_ota_blk_res_t;

/* Serves one ImageBlockRequest from the ring (or kicks a refill). */
zb_ota_blk_res_t zb_ota_read_block(uint16_t short_addr, const zbc_ota_ibr_t *req,
                                   uint8_t *buf, uint8_t *len_out, zbc_ota_hdr_t *hdr_out);

/* Records that a WAIT_FOR_DATA response was sent (diagnostic counter). */
void zb_ota_note_wait_sent(void);

/* Ends the admitted transfer when UpgradeEndRequest arrives. Returns true if it
 * matched the active transfer, filling `from_version` and `hdr_out`. */
bool zb_ota_note_end(uint16_t short_addr, const zbc_ota_uer_t *req, uint32_t *from_version, zbc_ota_hdr_t *hdr_out);

/* What a device has told us, for the endpoint to notify and for the UI. */
typedef struct {
    uint8_t  ep;              /* 0 when unknown */
    bool     manuf_known;
    uint16_t manuf_code;
    bool     type_known;
    uint16_t image_type;
    bool     version_known;
    uint32_t file_version;
    bool     hw_known;
    uint16_t hw_version;
    int64_t  queried_us;      /* last Query Next Image, 0 = never */
} zb_ota_device_t;

bool zb_ota_device_info(const uint8_t ieee[ZBC_IEEE_LEN], zb_ota_device_t *out);

/* A notify for a sleepy device, sent again when it is next heard from - see
 * zota_wake_* in zb_ota.c. */
void zb_ota_wake_arm(const uint8_t ieee[ZBC_IEEE_LEN]);
bool zb_ota_wake_heard(uint16_t short_addr);
bool zb_ota_wake_take(uint8_t ieee_out[ZBC_IEEE_LEN]);
void zb_ota_wake_sent(bool ok);
void zb_ota_notify_confirmed(uint16_t short_addr, uint8_t status);

/* `zigbee.ota` in /api/status, and a device's `ota` in /api/devices. */
cJSON *zb_ota_status_json(void);
void   zb_ota_add_device_json(cJSON *device, const uint8_t ieee[ZBC_IEEE_LEN]);

#ifdef __cplusplus
}
#endif
