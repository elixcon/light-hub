/* See matter_ble.h. */
#include "matter_ble.h"

#include "sdkconfig.h"
#include "esp_log.h"

#if CONFIG_ENABLE_CHIPOBLE && CONFIG_ENABLE_ESP32_BLE_CONTROLLER

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include <ble/Ble.h>
#include <platform/CHIPDeviceLayer.h>
#include <platform/ESP32/BLEManagerImpl.h>
#include <platform/ESP32/ChipDeviceScanner.h>
#include <platform/ESP32/nimble/blecent.h>

extern "C" void ble_store_config_init(void);

using namespace chip;
using namespace chip::DeviceLayer;
using namespace chip::DeviceLayer::Internal;

/* Two of CHIP's BLE central fixed from outside (--wrap, main/CMakeLists.txt). */

/* CHIP's scan ends after 60 s and tells nobody, so a pairing went on "looking"
 * for minutes with nothing listening. The pairing's own limit stops it instead
 * (matter_commission.cpp). It also listened without a pause: on the shared radio
 * that held Wi-Fi's frames back at the access point, and they arrived as a burst
 * of 10 KB of heap just when the device was found. Half the time is enough; a
 * device in pairing mode advertises many times a second. In units of 0.625 ms. */
#define SCAN_ITVL   160      /* 100 ms */
#define SCAN_WINDOW 80

extern "C" int __real_ble_gap_disc(uint8_t own_addr_type, int32_t duration_ms,
                                   const struct ble_gap_disc_params *params, ble_gap_event_fn *cb, void *cb_arg);
extern "C" int __wrap_ble_gap_disc(uint8_t own_addr_type, int32_t duration_ms,
                                   const struct ble_gap_disc_params *params, ble_gap_event_fn *cb, void *cb_arg)
{
    (void)duration_ms;
    struct ble_gap_disc_params p = *params;
    p.itvl   = SCAN_ITVL;
    p.window = SCAN_WINDOW;
    return __real_ble_gap_disc(own_addr_type, BLE_HS_FOREVER, &p, cb, cb_arg);
}

/* The tables a device's GATT services are read into: CHIP asks for 64 of each
 * kind, 6 KB, at the moment the heap is shortest. A Matter device has a handful;
 * the room here is for one that offers another protocol's services as well. */
#define PEER_SVCS 16
#define PEER_CHRS 48
#define PEER_DSCS 24

extern "C" int __real_peer_init(int max_peers, int max_svcs, int max_chrs, int max_dscs);
extern "C" int __wrap_peer_init(int max_peers, int max_svcs, int max_chrs, int max_dscs)
{
    (void)max_svcs;
    (void)max_chrs;
    (void)max_dscs;
    return __real_peer_init(max_peers, PEER_SVCS, PEER_CHRS, PEER_DSCS);
}

namespace {

const char *const BLE_TAG = "mble";

SemaphoreHandle_t s_mtx      = nullptr;
SemaphoreHandle_t s_sync_sem = nullptr;
bool              s_active   = false;

/* A teardown asked for with matter_ble_stop_async, until matter_ble_service has
 * done it. Under s_req_mux. */
portMUX_TYPE         s_req_mux   = portMUX_INITIALIZER_UNLOCKED;
bool                 s_stopping  = false;
bool                 s_stop_asked = false;
matter_ble_done_cb_t s_stop_cb   = nullptr;
intptr_t             s_stop_arg  = 0;

void ensure_mtx()
{
    if (!s_mtx) {
        s_mtx = xSemaphoreCreateMutex();
    }
}

void mble_on_reset(int reason)
{
    ESP_LOGW(BLE_TAG, "NimBLE host reset: reason=%d", reason);
}

void mble_on_sync(void)
{
    ESP_LOGI(BLE_TAG, "NimBLE host-controller synced");
    if (s_sync_sem) {
        xSemaphoreGive(s_sync_sem);
    }
}

void mble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void stop_nimble_hw(void)
{
    if (!ble_hs_is_enabled()) {
        return;
    }

    /* Cancel any low-level NimBLE scan/connect cleanly before stopping the host
     * (CHIP-level StopScan/delegate callbacks already ran under the CHIP lock). */
    if (ble_gap_disc_active()) {
        (void)ble_gap_disc_cancel();
    }
    if (ble_gap_conn_active()) {
        (void)ble_gap_conn_cancel();
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    int rc = nimble_port_stop();
    if (rc != 0) {
        ESP_LOGW(BLE_TAG, "nimble_port_stop returned %d", rc);
    }

    /* nimble_port_stop() wakes before nimble_host finishes nimble_port_freertos_deinit();
     * wait briefly so the host task is completely gone before nimble_port_deinit(). */
    for (int i = 0; i < 50 && xTaskGetHandle("nimble_host") != nullptr; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    esp_err_t derr = nimble_port_deinit();
    if (derr != ESP_OK) {
        ESP_LOGW(BLE_TAG, "nimble_port_deinit returned %s", esp_err_to_name(derr));
    }
}

/* Must be called on the CHIP thread or with PlatformMgr().LockChipStack() held!
 * Stops any CHIP BLE scanner (which synchronously invokes mDelegate->OnScanComplete
 * and BleConnectionDelegate callbacks) and closes all CHIP BLE endpoints. */
void close_chip_ble_endpoints(void)
{
    if (ChipDeviceScanner::GetInstance().mIsScanning) {
        (void)ChipDeviceScanner::GetInstance().StopScan();
    }
    if (Ble::BleLayer *ble = BLEMgr().GetBleLayer()) {
        ble->CloseAllBleConnections();
    }
}

/* CHIP keeps the tables above until the next pairing. peer_init frees the old
 * ones before it makes new, and nothing else does, so tables of one entry are
 * asked for: about 100 bytes. With the host stopped, under the CHIP stack lock. */
void free_peer_tables(void)
{
    for (uint16_t conn = 0; conn <= CONFIG_BT_NIMBLE_MAX_CONNECTIONS; conn++) {
        (void)peer_delete(conn);      /* one the stop left listed would point into them */
    }
    (void)__real_peer_init(1, 1, 1, 1);
}

void chip_barrier_work(intptr_t arg)
{
    SemaphoreHandle_t sem = reinterpret_cast<SemaphoreHandle_t>(arg);
    if (sem) {
        xSemaphoreGive(sem);
    }
}

} // namespace

void matter_ble_boot_quiesce(void)
{
    ensure_mtx();
    xSemaphoreTake(s_mtx, portMAX_DELAY);

    /* Ensure CHIP's BLEManagerImpl has advertising disabled and any pending
     * DriveBLEState() work flushed while NimBLE is still alive, so neither the
     * 30 s BleAdvTimeoutHandler nor later Wi-Fi connectivity events will ever
     * call NimBLE advertising APIs on a deinitialized host. */
    {
        PlatformMgr().LockChipStack();
        (void)BLEMgr().SetAdvertisingEnabled(false);
        PlatformMgr().UnlockChipStack();

        SemaphoreHandle_t done = xSemaphoreCreateBinary();
        if (done) {
            if (PlatformMgr().ScheduleWork(chip_barrier_work, reinterpret_cast<intptr_t>(done)) == CHIP_NO_ERROR) {
                (void)xSemaphoreTake(done, pdMS_TO_TICKS(1000));
            }
            vSemaphoreDelete(done);
        }
    }

    if (ble_hs_is_enabled()) {
        ESP_LOGI(BLE_TAG, "Quiescing NimBLE after Matter boot (on-demand mode)");
        stop_nimble_hw();
    }
    s_active = false;
    xSemaphoreGive(s_mtx);
}

esp_err_t matter_ble_start(void)
{
    /* The last pairing's teardown first: run later, it would take this one's
     * BLE down. */
    for (int i = 0; i < 500 && s_stopping; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_stopping) {
        ESP_LOGE(BLE_TAG, "The last BLE teardown has not finished");
        return ESP_ERR_INVALID_STATE;
    }

    ensure_mtx();
    xSemaphoreTake(s_mtx, portMAX_DELAY);

    if (s_active && ble_hs_is_enabled()) {
        xSemaphoreGive(s_mtx);
        return ESP_OK;
    }

    /* If a previous async teardown left NimBLE stopped, bring it up fresh. */
    if (!ble_hs_is_enabled()) {
        /* CHIP's scanner logs every advertisement around, in hex. */
        esp_log_level_set("BLE Scanner", ESP_LOG_WARN);

        s_sync_sem = xSemaphoreCreateBinary();
        if (!s_sync_sem) {
            xSemaphoreGive(s_mtx);
            return ESP_ERR_NO_MEM;
        }

        esp_err_t err = nimble_port_init();
        if (err != ESP_OK) {
            ESP_LOGE(BLE_TAG, "nimble_port_init failed: %s", esp_err_to_name(err));
            vSemaphoreDelete(s_sync_sem);
            s_sync_sem = nullptr;
            xSemaphoreGive(s_mtx);
            return err;
        }

        ble_hs_cfg.reset_cb          = mble_on_reset;
        ble_hs_cfg.sync_cb           = mble_on_sync;
        ble_hs_cfg.store_status_cb   = ble_store_util_status_rr;
        ble_hs_cfg.sm_bonding        = 0;

        ble_svc_gap_init();
        ble_svc_gatt_init();
        ble_store_config_init();
        nimble_port_freertos_init(mble_host_task);

        const BaseType_t synced = xSemaphoreTake(s_sync_sem, pdMS_TO_TICKS(5000));
        vSemaphoreDelete(s_sync_sem);
        s_sync_sem = nullptr;

        if (synced != pdTRUE) {
            ESP_LOGE(BLE_TAG, "Timed out waiting for NimBLE host-controller sync");
            stop_nimble_hw();
            xSemaphoreGive(s_mtx);
            return ESP_ERR_TIMEOUT;
        }

        /* Generate and program a random static address for Central scanning/connects. */
        ble_addr_t rnd = {};
        if (ble_hs_id_gen_rnd(0, &rnd) == 0) {
            (void)ble_hs_id_set_rnd(rnd.val);
        }
        (void)ble_hs_util_ensure_addr(1);
    }

    CHIP_ERROR cerr;
    {
        PlatformMgr().LockChipStack();
        cerr = BLEMgrImpl().ConfigureBle(0, true);
        PlatformMgr().UnlockChipStack();
    }
    if (cerr != CHIP_NO_ERROR) {
        ESP_LOGE(BLE_TAG, "ConfigureBle(central) failed: %" CHIP_ERROR_FORMAT, cerr.Format());
        stop_nimble_hw();
        xSemaphoreGive(s_mtx);
        return ESP_FAIL;
    }

    s_active = true;
    ESP_LOGI(BLE_TAG, "On-demand CHIPoBLE Central ready");
    xSemaphoreGive(s_mtx);
    return ESP_OK;
}

void matter_ble_stop(void)
{
    ensure_mtx();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (!s_active && !ble_hs_is_enabled()) {
        xSemaphoreGive(s_mtx);
        return;
    }

    /* Close CHIP's BLEEndPoints under the CHIP stack lock before stopping NimBLE. */
    PlatformMgr().LockChipStack();
    close_chip_ble_endpoints();
    PlatformMgr().UnlockChipStack();

    /* Brief settle so any GATT terminate packets flush cleanly before host stop. */
    vTaskDelay(pdMS_TO_TICKS(30));

    stop_nimble_hw();
    PlatformMgr().LockChipStack();
    free_peer_tables();
    PlatformMgr().UnlockChipStack();
    s_active = false;
    ESP_LOGI(BLE_TAG, "On-demand CHIPoBLE Central stopped");
    xSemaphoreGive(s_mtx);
}

void matter_ble_stop_async(matter_ble_done_cb_t done_cb, intptr_t arg)
{
    ensure_mtx();

    /* Close CHIP BLE endpoints immediately on the calling CHIP thread if possible
     * (caller is typically on the CHIP thread so the CHIP stack lock is held). */
    close_chip_ble_endpoints();

    if (!s_active && !ble_hs_is_enabled()) {
        if (done_cb) {
            (void)PlatformMgr().ScheduleWork(done_cb, arg);
        }
        return;
    }

    /* Nothing is allocated from here on: a pairing that failed for want of heap
     * is what most needs BLE's ~35 KB back, and a task's stack could not be had
     * then, which left BLE up and the board unreachable until a restart. */
    portENTER_CRITICAL(&s_req_mux);
    s_stopping   = true;
    s_stop_asked = true;
    if (done_cb) {
        s_stop_cb  = done_cb;
        s_stop_arg = arg;
    }
    portEXIT_CRITICAL(&s_req_mux);
}

void matter_ble_service(void)
{
    portENTER_CRITICAL(&s_req_mux);
    const bool asked = s_stop_asked;
    s_stop_asked     = false;
    portEXIT_CRITICAL(&s_req_mux);
    if (!asked) {
        return;
    }

    matter_ble_stop();

    /* Asked again meanwhile: the next call finds BLE down and ends it. */
    matter_ble_done_cb_t cb  = nullptr;
    intptr_t             arg = 0;
    portENTER_CRITICAL(&s_req_mux);
    if (!s_stop_asked) {
        cb         = s_stop_cb;
        arg        = s_stop_arg;
        s_stop_cb  = nullptr;
        s_stopping = false;
    }
    portEXIT_CRITICAL(&s_req_mux);
    if (cb && PlatformMgr().ScheduleWork(cb, arg) != CHIP_NO_ERROR) {
        ESP_LOGW(BLE_TAG, "The Matter task did not take the end of the BLE teardown");
    }
}

bool matter_ble_is_active(void)
{
    return s_active || s_stopping;
}

#else

void matter_ble_boot_quiesce(void) {}

esp_err_t matter_ble_start(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

void matter_ble_stop(void) {}

void matter_ble_stop_async(matter_ble_done_cb_t done_cb, intptr_t arg)
{
    (void)done_cb;
    (void)arg;
}

void matter_ble_service(void) {}

bool matter_ble_is_active(void)
{
    return false;
}

#endif
