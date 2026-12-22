/* The node's startup.
 *
 * Which mode this boot is in comes first (node_mode.c), and everything else follows
 * from it. Normally that is Zigbee alone: Wi-Fi, the web server, mDNS and the clock
 * never start, and neither do their tasks. Wi-Fi first when it runs at all, in the
 * hub's order, so coexistence is configured before 802.15.4 starts using the radio.
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_coexist.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"

#include "antenna.h"
#include "auth.h"
#include "button_db.h"
#include "crash_log.h"
#include "light_db.h"
#include "local_lights.h"
#include "node_buttons.h"
#include "node_http.h"
#include "node_main.h"
#include "node_proto.h"
#include "node_store.h"
#include "node_zb.h"
#include "ota.h"
#include "settings.h"
#include "thermal.h"
#include "wifi_manager.h"
#include "zb_coordinator.h"

/* partitions.csv as it is flashed, updater row included; main/CMakeLists.txt. */
extern const uint8_t own_table_start[] asm("_binary_partition_table_full_bin_start");
extern const uint8_t own_table_end[]   asm("_binary_partition_table_full_bin_end");

static const char *TAG = "node";

static node_mode_t      s_mode;
static uint8_t          s_minutes;
static volatile int64_t s_last_use;
static volatile bool    s_page_served;   /* somebody has used the page since boot */
static volatile bool    s_tell_hub;      /* the hub should hear of Wi-Fi's state again */

node_mode_t node_mode(void)
{
    return s_mode;
}

void node_touch(void)
{
    s_last_use    = esp_timer_get_time();
    s_page_served = true;
}

bool node_wifi_extend(uint8_t minutes)
{
    wifi_mgr_status_t w;
    if (s_mode != NODE_MODE_STATION) {
        return false;
    }
    wifi_manager_get_status(&w);
    if (!w.connected) {
        return false;
    }
    s_minutes  = minutes;
    s_last_use = esp_timer_get_time();
    s_tell_hub = true;
    return true;
}

static int64_t window_end(void)
{
    return node_window_end(s_mode, s_last_use, node_zb_joined_at(), s_minutes);
}

int node_window_left_s(void)
{
    const int64_t end = window_end();
    if (end == NODE_WINDOW_NEVER) {
        return -1;
    }
    const int64_t left = (end - esp_timer_get_time()) / 1000000;
    int           s    = left > 0 ? (int)left : 0;
    /* Ten presses with a network stored: the hotspot's own time may run out first. */
    wifi_mgr_status_t w;
    wifi_manager_get_status(&w);
    return w.temporary && w.returns_in_s < s ? w.returns_in_s : s;
}

/* Whichever mode comes next, every light comes back as it is now. This runs in every
 * planned restart, so it holds for the shared code's too (wifi_manager.c, http_util.c,
 * ota.c). A crash does not come through here, and is treated as a power cut. */
void local_lights_before_restart(void)
{
    local_lights_save_all();
    node_store_set_resume();
}

void node_restart_into(node_ask_t ask, uint8_t minutes)
{
    node_store_set_ask(ask, minutes);
    if (ask == NODE_ASK_HOTSPOT) {
        /* Its own one-shot, so it opens the hotspot whatever network is stored. Does
         * not return. */
        wifi_manager_setup_hotspot();
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
}

/* Only in a mode with Wi-Fi: normally nothing here wakes the chip. */
static void window_task(void *arg)
{
    (void)arg;
    uint8_t last_state = 0xFF;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (esp_timer_get_time() >= window_end()) {
            ESP_LOGW(TAG, "Wi-Fi's time is up: back to Zigbee alone");
            node_restart_into(NODE_ASK_NONE, 0);
        }
        /* The hub shows the address, so tell it as it changes. Every minute too: a
         * frame may be lost, and the hub keeps this in RAM. */
        wifi_mgr_status_t w;
        wifi_manager_get_status(&w);
        const uint8_t state = w.mode == WIFI_MGR_MODE_AP ? NODE_WIFI_HOTSPOT
                              : w.connected              ? NODE_WIFI_STATION
                                                         : NODE_WIFI_JOINING;
        static int ticks;
        /* It joined while somebody is on the setup hotspot. The hub needs a moment to look
         * at a new device; after that the receiver only holds the antenna against the
         * hotspot, and the restart at the end of the window brings Zigbee back. */
        if (s_mode == NODE_MODE_UNPAIRED && w.mode == WIFI_MGR_MODE_AP && node_zb_joined_at() &&
            esp_timer_get_time() - node_zb_joined_at() > NODE_INTERVIEW_US) {
            zb_coordinator_stop();
        }
        if (state != last_state || s_tell_hub || ++ticks >= 60) {
            uint8_t ip[4] = { 0 };
            esp_ip4_addr_t addr = { 0 };
            if (esp_netif_str_to_ip4(w.ip, &addr) == ESP_OK) {
                memcpy(ip, &addr.addr, 4);
            }
            /* Wi-Fi is usually up before Zigbee has rejoined, and then nothing went
             * out: told only once it has, or the hub would wait for the minute's
             * repeat to show the address. */
            if (node_zb_send_wifi_state(state, ip) == ESP_OK) {
                ticks      = 0;
                last_state = state;
                s_tell_hub = false;
            }
        }
    }
}

/* On Zigbee is this firmware's proof that a new image works: it usually has no Wi-Fi.
 * So is its page answering somebody: a paired node with no network to join comes back
 * from a Wi-Fi upload in its hotspot, where Zigbee stays off and no station joins,
 * and "Back to Zigbee" there restarts an image still on trial - a rollback of an
 * update that worked. */
bool ota_extra_boot_good(void)
{
    return node_zb_joined_at() != 0 || s_page_served;
}

/* A firmware upload comes back on Wi-Fi, so the page it came from sees it finish. */
void ota_before_handoff(void)
{
    node_store_set_ask(NODE_ASK_WIFI, 0);
}

/* A network was stored, or the one it could not reach is back, and a restart onto it
 * follows: the page said so. Without this a paired node would come up on Zigbee alone. */
void wifi_manager_before_joining(void)
{
    node_store_set_ask(NODE_ASK_WIFI, 0);
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    if (node_store_wipe_asked()) {
        ESP_LOGW(TAG, "Factory reset: erasing everything");
        /* A hub's Matter keys are in a partition of their own, and a node does not use
         * it. First, since the request to wipe is in the other one. */
        const esp_err_t matter = nvs_flash_erase_partition("nvs_matter");
        if (matter != ESP_OK) {
            ESP_LOGE(TAG, "Could not erase nvs_matter (%s)", esp_err_to_name(matter));
        }
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }
    crash_log_init();

    /* A flash that held a hub keeps its lights, Wi-Fi and keys; only the coordinator's
     * network has to go. Erased directly, since the stack's own reset restarts. */
    if (node_store_foreign()) {
        err = node_zb_forget_network();
        ESP_LOGW(TAG, "First boot on this flash: stored Zigbee network forgotten (%s)", esp_err_to_name(err));
        if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) {
            node_store_claim();
        }
    }

    ota_set_own_table(own_table_start, (size_t)(own_table_end - own_table_start));

    ESP_ERROR_CHECK(settings_init());
    antenna_apply();   /* before either radio */
    ESP_ERROR_CHECK(light_db_init());
    /* A hub's remotes and sensors mean nothing here, and would take the places. */
    button_db_wired_only(NODE_MAX_KEYS);
    ESP_ERROR_CHECK(button_db_init());
    ESP_ERROR_CHECK(auth_init());

    const node_ask_t ask = node_store_take_ask(&s_minutes);
    s_mode = node_mode_decide(node_store_paired(), ask, wifi_manager_has_credentials());
    ESP_LOGW(TAG, "Mode %d", s_mode);

    /* Before the lights are set up: a mode change should not flash or lose them. */
    if (node_store_take_resume()) {
        local_lights_resume_once();
    }
    thermal_start();
    ESP_ERROR_CHECK(local_lights_start());
    ESP_ERROR_CHECK(node_buttons_start());

    const bool wifi = s_mode != NODE_MODE_ZIGBEE;
    if (wifi) {
        ESP_ERROR_CHECK(esp_event_loop_create_default());   /* only Wi-Fi posts to it */
        ESP_ERROR_CHECK(wifi_manager_start());
        wifi_manager_set_modem_sleep(settings_wifi_sleep());
        ESP_ERROR_CHECK(node_http_start());
        s_last_use = esp_timer_get_time();
        xTaskCreate(window_task, "node_window", 3072, NULL, 3, NULL);
    }

    /* Whichever mode: a new image is confirmed once Zigbee or Wi-Fi is up, or by the
     * uptime fallback. Before anything can restart. */
    ota_init();

    /* A paired node in its hotspot keeps quiet on Zigbee: a listening receiver holds the
     * antenna against hotspot clients. Unpaired, it does listen, only while it looks. */
    if (s_mode == NODE_MODE_HOTSPOT) {
        ESP_LOGW(TAG, "Setup hotspot is up: Zigbee stays off");
        /* node_zb_start() makes this call otherwise, and Wi-Fi needs it with no
         * 802.15.4 at all: after a cold reset it scans zero networks without it. */
        const esp_err_t coex = esp_coex_wifi_i154_enable();
        if (coex != ESP_OK) {
            ESP_LOGE(TAG, "Could not enable Wi-Fi coexistence (%s)", esp_err_to_name(coex));
        }
        return;
    }
    ESP_ERROR_CHECK(node_zb_start());
}
