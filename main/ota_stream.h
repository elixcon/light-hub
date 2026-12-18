/* Shared on-demand firmware streaming buffer for Zigbee OTA and Thread (Matter) OTA.
 *
 * Neither a Zigbee image nor a Matter image fits in flash or RAM on the ESP32-C6
 * beside the running stacks. This module owns the single 16 KiB piecewise RAM
 * ring (16 x 1 KiB pieces), the single on-demand HTTP/HTTPS Range fetch task
 * (also reused for short-lived CSA DCL lookups), the browser chunk push receiver,
 * and the BLE-pairing heap hold (`ota_stream_hold` / `ota_stream_unhold`).
 *
 * Only one owner (Zigbee OTA or Thread OTA) holds the stream at a time, and
 * never while a Matter BLE pairing holds the heap: each needs most of the free
 * SRAM (up to 16 KiB ring + 8 KiB fetch stack + ~36 KiB TLS handshake, or ~39 KiB
 * for NimBLE).
 *
 * Threading:
 *   All state is guarded by one spinlock (s_mux), held only for metadata and
 *   copies of at most one block. Never takes Zigbee, OpenThread, or CHIP locks. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OTA_STREAM_URL_MAX      512u
#define OTA_STREAM_ERR_MAX      128u
#define OTA_STREAM_STALL_US     (120 * 1000000LL)

typedef enum {
    OTA_OWNER_NONE = 0,
    OTA_OWNER_ZIGBEE,
    OTA_OWNER_THREAD,
} ota_owner_t;

typedef enum {
    OTA_SRC_NONE = 0,
    OTA_SRC_URL,
    OTA_SRC_PUSH,
} ota_src_t;

typedef enum {
    OTA_READ_OK = 0,
    OTA_READ_WAIT,
    OTA_READ_EOF,
    OTA_READ_ABORT,
} ota_read_res_t;

/* Owner hooks invoked outside s_mux. */
typedef struct {
    /* Called with the ctx of ota_stream_start_*, before that returns: ownership
     * is claimed, and the owner's own state is to start afresh. */
    void (*on_accepted)(void *ctx);
    /* Called on the fetch task with the first `have` bytes of a URL probe.
     * Returns NULL on valid header (filling `*base_offset_out` and `*total_out`),
     * or a human-readable error message. */
    const char *(*parse_header)(const uint8_t *buf, size_t have, uint32_t remote_total,
                                uint32_t *base_offset_out, uint32_t *total_out);
    /* Called on the fetch task after the initial URL probe buffered the start. */
    void (*on_url_ready)(uint32_t pieces_buffered);
    /* Called after new piece(s) are committed to the ring or the stream is cleared. */
    void (*on_data_ready)(void);
    /* Called when another owner replaces an idle/stalled/finished stream. */
    void (*on_evicted)(void);
} ota_stream_ops_t;

typedef struct {
    bool      owned;
    bool      have;
    bool      probing;
    ota_src_t src;
    uint32_t  total_size;
    uint32_t  ring_bytes;
    uint32_t  buffered;
    bool      need;
    uint32_t  need_offset;
    uint32_t  need_len;
    uint32_t  fetches;
    uint32_t  fetch_errors;
    char      error[OTA_STREAM_ERR_MAX];
} ota_stream_stats_t;

/* Call once at boot. */
esp_err_t ota_stream_init(void);

/* Coordinates heap between BLE Matter pairing and firmware downloads/DCL checks.
 * Returns false (leaving state unchanged) while a probe, fetch, DCL check, or
 * active transfer is running. Until ota_stream_unhold(), no new stream/fetch
 * starts and all ring buffers are freed. */
bool ota_stream_hold(void);
void ota_stream_unhold(void);
bool ota_stream_is_held(void);

/* True when `owner` owns a probed/ready image (not probing). */
bool ota_stream_has_image(ota_owner_t owner);
bool ota_stream_is_probing(ota_owner_t owner);

/* The functions below that can refuse answer ESP_OK, or the class of refusal with
 * a sentence for the user in `*why` (left alone on ESP_OK): ESP_ERR_INVALID_ARG
 * for a request that can never work, ESP_ERR_INVALID_STATE for one that can
 * later, ESP_ERR_NO_MEM, and from the owners ESP_ERR_NOT_FOUND. `ctx` is handed
 * to ops->on_accepted and not kept. */

/* Starts streaming from an HTTP/HTTPS URL on behalf of `owner`. `head_cap` is
 * the maximum prefix bytes to pass to `ops->parse_header` (clamped to ring size). */
esp_err_t ota_stream_start_url(ota_owner_t owner, const ota_stream_ops_t *ops, const char *url,
                               size_t head_cap, void *ctx, const char **why);

/* Starts a browser-pushed local file stream of `total_size` bytes. */
esp_err_t ota_stream_start_push(ota_owner_t owner, const ota_stream_ops_t *ops,
                                uint32_t total_size, void *ctx, const char **why);

/* Receives 1 KiB-aligned raw bytes for an active push stream owned by `owner`,
 * and answers `req` using `status_json()` (returning a freshly allocated cJSON*). */
esp_err_t ota_stream_handle_chunk(ota_owner_t owner, httpd_req_t *req, uint32_t offset,
                                  cJSON *(*status_json)(void));

/* Runs a short-lived HTTPS job (e.g. CSA DCL lookup) on the single fetch task
 * slot, respecting BLE pairing hold, active downloads, and minimum heap. */
typedef void (*ota_oneshot_fn_t)(void *ctx);
esp_err_t ota_stream_run_oneshot(ota_owner_t owner, ota_oneshot_fn_t fn, void *ctx, const char **why);

/* Lifecycle notifications from the active owner's transfer state machine. */
void ota_stream_xfer_begin(ota_owner_t owner);
void ota_stream_xfer_end(ota_owner_t owner);
void ota_stream_xfer_abort(ota_owner_t owner);

/* Reads `len` bytes starting at `offset` from the ring if `owner` owns it and
 * has a ready image. Advances the keep-behind eviction window and kicks proactive
 * background refill. */
ota_read_res_t ota_stream_read(ota_owner_t owner, uint32_t offset, uint8_t *out, uint32_t len);

/* Kicks background refill (URL mode) or updates `need_offset`/`need_len` (push). */
void ota_stream_kick_refill(ota_owner_t owner, uint32_t cursor_offset);

/* Cancels and clears the stream if currently owned by `owner`. */
void ota_stream_clear(ota_owner_t owner);

/* Snapshot of ring/fetch stats for `owner` (zeros if owned by another/none). */
void ota_stream_get_stats(ota_owner_t owner, uint32_t cursor_offset, ota_stream_stats_t *out);

/* Adds what both owners' status JSON says of the stream itself. `fail` (may be
 * NULL) is the owner's own reason, told when the stream has none. */
void ota_stream_add_json(cJSON *o, const ota_stream_stats_t *st, const char *fail);

/* True when an HTTP redirect target is permitted (blocks https:// -> http://). */
bool ota_stream_redirect_allowed(bool orig_https, const char *location);

#ifdef __cplusplus
}
#endif
