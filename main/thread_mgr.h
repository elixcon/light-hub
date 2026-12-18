/* Local Thread network manager for Matter-over-Thread devices (IKEA Kajplats
 * lights, IKEA Bilresa remotes) sharing the single ESP32-C6 802.15.4 radio with
 * Zigbee via components/ieee802154's Multi-PAN Radio Multiplexer.
 *
 * Always forms light-hub's own Thread FTD Leader network locked to Zigbee's
 * channel with a distinct PAN ID, runs an on-chip SRP + DNS-SD Server so local
 * Thread Matter nodes resolve with zero external Border Router, and coordinates
 * channel migrations together with Zigbee. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool     running;
    uint8_t  channel;
    uint16_t pan_id;
    uint8_t  role;          /* otDeviceRole */
    uint8_t  child_count;
    uint8_t  srp_hosts;
    char     network_name[17];
    uint8_t  ext_pan_id[8];
} thread_status_t;

/* Start the local OpenThread FTD stack, locked to `channel` (11..26) and
 * avoiding `zb_pan_id`. Safe to call after Zigbee is up. */
esp_err_t thread_mgr_start(uint8_t channel, uint16_t zb_pan_id);

/* Disable the Thread network interface and radio (e.g. when Zigbee stops for
 * the fallback SoftAP). Safe to call even if Thread was never started. */
void thread_mgr_stop(void);

/* Return true once OpenThread has initialized and started its network. */
bool thread_mgr_is_started(void);

/* Lock-free check: true when OpenThread is active and attached (child/router/leader). */
bool thread_mgr_is_attached(void);

/* Return current operational status. */
void thread_mgr_get_status(thread_status_t *out);

/* Copy the Active Operational Dataset TLVs (for Matter NetworkCommissioning
 * AddOrUpdateThreadNetwork). Returns ESP_OK and sets *len_inout. */
esp_err_t thread_mgr_get_dataset_tlvs(uint8_t *buf, size_t *len_inout);

/* Schedule a Thread Pending Operational Dataset channel migration to `new_ch`
 * (delay_ms before switching) to keep Thread locked to Zigbee. Refused while
 * Thread is not running; thread_mgr_follow starts it on the right channel. */
esp_err_t thread_mgr_migrate_channel(uint8_t new_ch, uint32_t delay_ms);

/* Called when Zigbee lands on (or falls back to) `channel`: locks the radio mux
 * immediately if Thread is already there or not running, or as soon as Thread's
 * pending channel change completes; and starts Thread if it is not running. */
void thread_mgr_follow(uint8_t channel, uint16_t zb_pan_id);

/* Resolve a Matter operational service (`<compressedFabricId>-<nodeId>`) from
 * the local SRP Server table.
 *
 * Returns ESP_OK on match. All output pointers are optional (may be NULL) so
 * callers can probe for registration without copying records.
 *  - `ip6_out` / `addr_count_inout`: up to *addr_count_inout IPv6 addresses
 *    (16 bytes each), ordered with on-mesh ULA / ML-EID ahead of RLOC / LL.
 *  - `port_out`: service UDP/TCP port (typically 5540).
 *  - `lwip_netif_out`: lwIP `struct netif *` for the OpenThread interface.
 *  - `host_out` / `host_cap`: short hostname (without domain suffix).
 *  - `txt_out` / `txt_len_inout`: raw DNS wire-format TXT bytes. */
#define THREAD_SRP_MAX_ADDRS 4

esp_err_t thread_mgr_srp_resolve(const char *instance_name,
                                 uint8_t ip6_out[][16], size_t *addr_count_inout,
                                 uint16_t *port_out, void **lwip_netif_out,
                                 char *host_out, size_t host_cap,
                                 uint8_t *txt_out, size_t *txt_len_inout);

/* Advertises light-hub's own Matter operational service (`<cfid>-<own_node_id>._matter._tcp`)
 * via OpenThread's DNS-SD Server so local Thread devices (e.g. OTA Requestors
 * initiating CASE for QueryImage, BDX, or post-reboot NotifyUpdateApplied) can
 * resolve the hub's on-mesh IPv6 address and Matter UDP port. Safe to call
 * before or after thread_mgr_start(). Pass 0 to clear. */
void thread_mgr_set_matter_service(uint64_t compressed_fabric_id, uint64_t own_node_id, uint16_t port);

#ifdef __cplusplus
}
#endif
