/* On-demand CHIPoBLE Central lifecycle for direct BLE commissioning of
 * Matter-over-Thread devices (IKEA Kajplats lights, IKEA Bilresa remotes).
 *
 * BLE is quiesced immediately after esp_matter::start() and stays off during
 * steady-state operation so 100% of the shared 2.4 GHz radio time and ~35 KB
 * of NimBLE/BT-controller heap belong to Wi-Fi + Zigbee + Thread. When the
 * user pairs a factory-new Matter-over-Thread device, matter_ble_start()
 * brings up NimBLE in Central mode, and matter_ble_stop_async() tears it down
 * as soon as Thread credentials are handed off (or pairing ends). */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Tear down the NimBLE stack that BLEManagerImpl started during esp_matter::start(),
 * freeing its dynamic heap and turning the BLE radio off while keeping CHIP's
 * BleLayer and Transport::BLE ready for future on-demand pairings. Call once
 * from matter_bridge_start() (not on the CHIP thread). */
void matter_ble_boot_quiesce(void);

/* Start NimBLE in CHIPoBLE Central mode for an active pairing session.
 * Blocks briefly (~300 ms) while BT controller + NimBLE host sync; call from a
 * worker task (never from the CHIP thread). Repeatable across pairings. */
esp_err_t matter_ble_start(void);

/* Tear down NimBLE synchronously (call off the CHIP thread). */
void matter_ble_stop(void);

/* Ask for NimBLE to be torn down (call on the CHIP thread, e.g. from
 * on_connect_net or cleanup_work). matter_ble_service does it, and allocates
 * nothing for it. When done, `done_cb(arg)` is invoked on the CHIP thread via
 * PlatformMgr::ScheduleWork. */
typedef void (*matter_ble_done_cb_t)(intptr_t arg);
void matter_ble_stop_async(matter_ble_done_cb_t done_cb, intptr_t arg);

/* Does a teardown matter_ble_stop_async asked for, which can take a second or
 * two; otherwise returns at once. The bridge task calls it on every round, at
 * least every 100 ms. */
void matter_ble_service(void);

/* True while NimBLE Central is active (or starting/stopping) for commissioning. */
bool matter_ble_is_active(void);

#ifdef __cplusplus
}
#endif
