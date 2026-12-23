/* Matter-over-Thread OTA firmware updates (OTA Software Update Provider 0x0029
 * + async BDX sender + on-demand CSA MainNet DCL lookup).
 *
 * Restricted strictly to devices joined to light-hub's own local Thread network
 * (e.g. IKEA KAJPLATS lights and IKEA BILRESA remotes). Wi-Fi Matter devices
 * and bridged endpoints behind external hubs stay on their primary ecosystem.
 *
 * Uses the shared 16 KiB RAM ring buffer, on-demand HTTP/HTTPS Range fetcher,
 * browser chunk push receiver, and BLE-pairing heap hold in ota_stream.c so
 * images of any size stream with zero flash partition and zero idle TLS RAM.
 *
 * Threading:
 *   HTTP task:   thread_ota_start_url, thread_ota_start_push,
 *                thread_ota_handle_chunk, thread_ota_forget,
 *                thread_ota_set_target, thread_ota_notify, thread_ota_ask,
 *                thread_ota_check, thread_ota_status_json,
 *                thread_ota_add_device_json.
 *   CHIP task:   OTAProviderDelegate callbacks, BDX ExchangeDelegate,
 *                AnnounceOTAProvider, DefaultOTAProviders write, ep0 reads.
 *   Fetch task:  on-demand CSA DCL check + HTTP/HTTPS Range refills. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"
#include "esp_http_server.h"

#include "matter_ota_file.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Returns the chip::app::Clusters::OTAProviderDelegate* singleton for Endpoint 0. */
void *thread_ota_provider_delegate(void);

/* The functions with a `why` can refuse: see ota_stream.h. */

/* Starts streaming a Matter .ota image from an HTTP/HTTPS URL for local Thread
 * node `node_id` (required, non-zero). */
esp_err_t thread_ota_start_url(uint64_t node_id, const char *url, const zbc_mota_expect_t *expect,
                               const char **why);

/* Starts a browser-pushed local Matter .ota stream from its decoded header
 * (16 + HeaderSize bytes, <= ZBC_MOTA_HDR_MAX). */
esp_err_t thread_ota_start_push(uint64_t node_id, const uint8_t *hdr_bytes, size_t hdr_len,
                                const char **why);

/* Receives 1 KiB-aligned raw bytes for an active Thread OTA push stream. */
esp_err_t thread_ota_handle_chunk(httpd_req_t *req, uint32_t offset);

/* Cancels any active Thread OTA stream, aborts BDX if in flight, clears target. */
void thread_ota_forget(void);

/* Sets the single admitted local Thread target node (0 clears target). */
esp_err_t thread_ota_set_target(uint64_t node_id, const char **why);

/* Sends DefaultOTAProviders (best-effort) + AnnounceOTAProvider to `node_id`
 * (or arms sleepy ICD wake-announce if it is asleep). */
esp_err_t thread_ota_notify(uint64_t node_id, const char **why);

/* Reads Endpoint 0 BasicInformation (SoftwareVersion, SoftwareVersionString,
 * HardwareVersion) and OtaSoftwareUpdateRequestor attributes from `node_id`
 * (or arms sleepy ICD wake-read). */
esp_err_t thread_ota_ask(uint64_t node_id, const char **why);

/* Starts an asynchronous CSA MainNet DCL update lookup for `node_id` on the
 * shared fetch task slot. Progress and candidate appear in thread_ota_status_json(). */
esp_err_t thread_ota_check(uint64_t node_id, const char **why);

/* `thread.ota` in /api/status (and GET /api/thread/ota), and a local Thread
 * device's `ota` object in /api/devices. */
cJSON *thread_ota_status_json(void);
/* What /api/state answers instead of everything else while a device downloads an
 * image that the coordinator fetches itself, NULL at any other time. The TLS stream
 * leaves too little memory for a full answer. */
cJSON *thread_ota_busy_json(void);
void   thread_ota_add_device_json(cJSON *device, uint64_t node_id);

#ifdef __cplusplus
}
#endif
