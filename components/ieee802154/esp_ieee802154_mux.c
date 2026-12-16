/* Native single-chip IEEE 802.15.4 Radio Multiplexer for OpenThread + Zigbee.
 *
 * Maps OpenThread onto ESP_IEEE802154_MULTIPAN_0 (client 0) and Zigbee onto
 * ESP_IEEE802154_MULTIPAN_1 (client 1), sharing ESP-IDF's stock
 * esp_ieee802154_dev.c / pib / ack / sec / frame drivers underneath.
 *
 * Concurrency & ISR discipline:
 *   - All shared mux state is protected by ieee802154_enter_critical() /
 *     ieee802154_exit_critical() (which masks radio interrupts on single-core
 *     ESP32-C6 and nests safely with esp_ieee802154_dev.c's ISR).
 *   - Queued TX frames are NEVER started inside ieee802154_mux_isr_transmit_*
 *     because esp_ieee802154_dev.c runs next_operation() -> enable_rx() at the
 *     end of ieee802154_isr(). Instead, the ISR wakes a dedicated high-priority
 *     worker task ("i154_mux") via vTaskNotifyGiveFromISR(), which starts the
 *     next queued TX cleanly in task context without starving behind low-prio
 *     tasks or sharing the 2 KiB Tmr Svc stack.
 *   - Shared RX frames (broadcast PAN 0xFFFF, beacons, or promiscuous fan-out)
 *     are tracked by per-client bitmask in s_shared_rx[] BEFORE invoking
 *     callbacks so synchronous receive_handle_done() inside a callback cannot
 *     free the buffer prematurely. */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_bit_defs.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_ieee802154.h"
#include "esp_ieee802154_ack.h"
#include "esp_ieee802154_dev.h"
#include "esp_ieee802154_frame.h"
#include "esp_ieee802154_mux.h"
#include "esp_ieee802154_pib.h"
#include "esp_ieee802154_sec.h"
#include "esp_ieee802154_util.h"
#include "esp_log.h"
#include "esp_phy_init.h"
#include "hal/ieee802154_ll.h"
#include "hal/ieee802154_common_ll.h"

/* >>> host-test region: radio-mux <<< */

#ifdef ZBC_HOST_TEST
#define MUX_IRAM_ATTR
#else
#define MUX_IRAM_ATTR IRAM_ATTR
#endif

#define MUX_CLIENT_OT 0
#define MUX_CLIENT_ZB 1
#define MUX_CLIENT_N  2

#define MUX_PAN_BROADCAST 0xFFFFu

/* Parse destination PAN ID (or source PAN ID for Beacon frames) from a raw
 * length-prefixed IEEE 802.15.4 frame (frame[0] = PSDU length including FCS).
 * Handles 2003/2006 (v0/v1) and 2015 (v2) PAN ID compression rules. */
static MUX_IRAM_ATTR void mux_parse_frame_pan(const uint8_t *frame, uint16_t *out_pan,
                                              bool *out_has_pan, bool *out_is_beacon)
{
    *out_pan = MUX_PAN_BROADCAST;
    *out_has_pan = false;
    *out_is_beacon = false;

    if (!frame || frame[0] < 3) {
        return;
    }

    const uint8_t len      = frame[0] & 0x7Fu;
    const uint8_t fcf0     = frame[1];
    const uint8_t fcf1     = frame[2];
    const uint8_t ftype    = fcf0 & 0x07u;
    const bool    pan_comp = (fcf0 & 0x40u) != 0;
    const uint8_t dst_mode = (fcf1 >> 2) & 0x03u; /* 0=none, 2=short, 3=ext */
    const uint8_t frame_v  = (fcf1 >> 4) & 0x03u; /* 0=2003, 1=2006, 2=2015 */
    const uint8_t src_mode = (fcf1 >> 6) & 0x03u;
    const bool    seq_supp = (frame_v == 2) && ((fcf1 & 0x01u) != 0);

    *out_is_beacon = (ftype == 0);
    if (ftype == 2) {
        /* ACK frame: never routed via RX path in normal operation. */
        return;
    }

    /* Offset into frame[] (1-based after PHR length byte): FCF=2, Seq=0|1. */
    uint8_t off = (uint8_t)(1 + 2 + (seq_supp ? 0 : 1));

    bool dst_pan_present = false;
    bool src_pan_present = false;

    if (frame_v < 2) {
        /* IEEE 802.15.4-2003 / 2006 rules */
        dst_pan_present = (dst_mode != 0);
        src_pan_present = (src_mode != 0) && (!pan_comp || dst_mode == 0);
    } else {
        /* IEEE 802.15.4-2015 Table 7-2 PAN ID Compression rules */
        if (dst_mode == 0 && src_mode == 0) {
            dst_pan_present = pan_comp;
        } else if (dst_mode != 0 && src_mode == 0) {
            dst_pan_present = !pan_comp;
        } else if (dst_mode == 0 && src_mode != 0) {
            src_pan_present = !pan_comp;
        } else if (dst_mode == 3 && src_mode == 3) {
            dst_pan_present = !pan_comp;
            src_pan_present = false;
        } else {
            /* short+short, short+ext, ext+short */
            dst_pan_present = true;
            src_pan_present = !pan_comp;
        }
    }

    if (dst_pan_present) {
        if ((uint8_t)(off + 2) <= (uint8_t)(len + 1)) {
            *out_pan = (uint16_t)frame[off] | ((uint16_t)frame[off + 1] << 8);
            *out_has_pan = true;
        }
        return;
    }

    /* Beacons typically have dst_mode=0, src_mode!=0 -> use source PAN ID. */
    if (*out_is_beacon && src_pan_present) {
        if (dst_mode == 2) {
            off += 2;
        } else if (dst_mode == 3) {
            off += 8;
        }
        if ((uint8_t)(off + 2) <= (uint8_t)(len + 1)) {
            *out_pan = (uint16_t)frame[off] | ((uint16_t)frame[off + 1] << 8);
            *out_has_pan = true;
        }
    }
}

/* Decide which client bitmask (BIT(0)=OT, BIT(1)=ZB) should receive a frame. */
static MUX_IRAM_ATTR uint8_t mux_route_rx_mask(uint8_t mpf_index, bool has_pan, uint16_t pan, bool is_beacon,
                                               const uint16_t client_pan[MUX_CLIENT_N],
                                               const bool client_enabled[MUX_CLIENT_N],
                                               const bool client_promisc[MUX_CLIENT_N])
{
    uint8_t mask = 0;

    if (mpf_index < MUX_CLIENT_N) {
        if (client_enabled[mpf_index]) {
            mask |= (uint8_t)(1u << mpf_index);
        }
        uint8_t other = (uint8_t)(mpf_index ^ 1u);
        if (client_enabled[other] && client_promisc[other]) {
            mask |= (uint8_t)(1u << other);
        }
        return mask;
    }

    /* Broadcast address, broadcast PAN, beacon, or unmatched frame. */
    if (!has_pan || pan == MUX_PAN_BROADCAST) {
        for (uint8_t i = 0; i < MUX_CLIENT_N; i++) {
            if (client_enabled[i]) {
                mask |= (uint8_t)(1u << i);
            }
        }
        return mask;
    }

    for (uint8_t i = 0; i < MUX_CLIENT_N; i++) {
        if (!client_enabled[i]) {
            continue;
        }
        if (client_pan[i] == pan || client_pan[i] == MUX_PAN_BROADCAST || client_promisc[i]) {
            mask |= (uint8_t)(1u << i);
        }
    }

    /* Foreign beacons during an active scan (when stack still keeps its own
     * PAN programmed) should reach enabled clients rather than be dropped. */
    if (mask == 0 && is_beacon) {
        for (uint8_t i = 0; i < MUX_CLIENT_N; i++) {
            if (client_enabled[i]) {
                mask |= (uint8_t)(1u << i);
            }
        }
    }
    return mask;
}

/* Decide whether client's set_channel(req_ch) should retune the radio hardware
 * or stay virtualized while the locked channel / survey policy is active. */
static bool mux_channel_should_apply_hw(uint8_t client, uint8_t req_ch, uint8_t locked_ch,
                                        uint8_t trans_old, uint8_t trans_new, bool survey_active)
{
    if (req_ch < 11 || req_ch > 26) {
        return false;
    }
    if (survey_active) {
        /* Zigbee owns the hardware channel exclusively during a channel survey. */
        return (client == MUX_CLIENT_ZB);
    }
    if (locked_ch == 0) {
        return true;
    }
    if (trans_new != 0 && (req_ch == trans_new || req_ch == trans_old)) {
        return true;
    }
    return (req_ch == locked_ch);
}

/* Decide whether client may transmit on the current hardware channel. */
static bool mux_tx_channel_matches_hw(uint8_t client_ch, uint8_t hw_ch)
{
    return (client_ch == 0 || hw_ch == 0 || client_ch == hw_ch);
}

/* >>> end host-test region: radio-mux <<< */

#ifndef ZBC_HOST_TEST

typedef struct {
    bool    valid;
    uint8_t *frame;
    uint8_t key[IEEE802154_SECURITY_KEY_SIZE];
    uint8_t addr[IEEE802154_SECURITY_ADDR_SIZE];
} mux_tx_sec_t;

typedef struct {
    bool                           enabled;
    bool                           want_rx;
    bool                           promiscuous;
    bool                           rx_when_idle;
    bool                           coordinator;
    uint8_t                        channel;
    uint16_t                       panid;
    esp_ieee802154_event_cb_list_t cbs;
    bool                           has_cbs;
    mux_tx_sec_t                   tx_sec;
} mux_client_t;

typedef struct {
    bool                        valid;
    esp_ieee802154_mux_client_t client;
    const uint8_t               *frame;
    bool                        cca;
    bool                        timed;
    uint32_t                    time;
    mux_tx_sec_t                sec;
} mux_tx_req_t;

typedef struct {
    const uint8_t *frame;
    uint8_t       ref_mask;
} mux_shared_rx_t;

typedef struct {
    bool    pending;
    int8_t  power;
} mux_virt_ed_t;

static mux_client_t s_client[MUX_CLIENT_N] = {
    [ESP_IEEE802154_MUX_OT] = { .panid = MUX_PAN_BROADCAST },
    [ESP_IEEE802154_MUX_ZB] = { .panid = MUX_PAN_BROADCAST },
};

static uint8_t s_enable_count = 0;

/* Channel lock / migration / survey policy state. */
static uint8_t s_locked_channel = 0;
static uint8_t s_trans_old_ch   = 0;
static uint8_t s_trans_new_ch   = 0;
static bool    s_survey_active  = false;
static uint8_t s_survey_home_ch = 0;

/* TX arbitration state. */
static bool                        s_tx_active = false;
static esp_ieee802154_mux_client_t s_tx_owner  = ESP_IEEE802154_MUX_ZB;
static const uint8_t               *s_tx_frame = NULL;
static mux_tx_req_t                s_tx_queue[MUX_CLIENT_N];
static uint8_t                     s_tx_q_head = 0;
static uint8_t                     s_tx_q_count = 0;
static bool                        s_tx_drain_pending = false;

/* Enh-ACK generation state (tracks HW TX_SFD_DONE ownership for Enh-ACKs). */
static bool          s_in_enh_ack_gen   = false;
static const uint8_t *s_last_enhack_buf = NULL;

/* Energy detect arbitration state. */
static bool                        s_ed_active = false;
static esp_ieee802154_mux_client_t s_ed_owner  = ESP_IEEE802154_MUX_ZB;
static mux_virt_ed_t               s_virt_ed[MUX_CLIENT_N];
static bool                        s_virt_ed_pending = false;
static uint32_t                    s_zb_ed_abort_mask = 0;

/* Dedicated high-priority worker task for queued TX & deferred virtual events. */
#define MUX_WORKER_PRIO   18
#define MUX_WORKER_STACK  2048    /* 0.5 KB used */
static TaskHandle_t s_mux_task = NULL;

/* Shared RX buffer reference table (only populated for 2-client fan-out). */
static mux_shared_rx_t s_shared_rx[CONFIG_IEEE802154_RX_BUFFER_SIZE];

/* Deferred off-channel TX fail notifications (avoid synchronous re-entry). */
typedef struct {
    bool                       pending;
    const uint8_t              *frame;
    esp_ieee802154_tx_error_t  err;
} mux_virt_tx_fail_t;
static mux_virt_tx_fail_t s_virt_tx_fail[MUX_CLIENT_N];

/* Diagnostic counters. */
static esp_ieee802154_mux_stats_t s_stats;

static inline bool valid_client(esp_ieee802154_mux_client_t c)
{
    return (c == ESP_IEEE802154_MUX_OT || c == ESP_IEEE802154_MUX_ZB);
}

static void mux_sync_hw_flags_locked(void)
{
    bool any_promisc = false;
    bool all_promisc = true;
    bool any_rx_idle = false;
    bool any_coord   = false;
    bool any_enabled = false;

    for (int i = 0; i < MUX_CLIENT_N; i++) {
        if (!s_client[i].enabled) {
            continue;
        }
        any_enabled = true;
        any_promisc |= s_client[i].promiscuous;
        all_promisc &= s_client[i].promiscuous;
        any_rx_idle |= s_client[i].rx_when_idle;
        any_coord   |= s_client[i].coordinator;
    }

    ieee802154_pib_set_promiscuous(any_promisc);
    /* Keep auto-ACK and Enh-ACK active unless EVERY enabled client is in
     * promiscuous mode, so one client never disables the other's ACKs. */
    bool acks_on = !(any_enabled && all_promisc);
    ieee802154_pib_set_auto_ack_rx(acks_on);
    ieee802154_pib_set_auto_ack_tx(acks_on);
    ieee802154_pib_set_enhance_ack_tx(acks_on);
    ieee802154_pib_set_rx_when_idle(any_rx_idle);
    ieee802154_pib_set_coordinator(any_coord);
}

static void IRAM_ATTR mux_dispatch_tx_done(esp_ieee802154_mux_client_t client,
                                           const uint8_t *frame, const uint8_t *ack,
                                           esp_ieee802154_frame_info_t *ack_info)
{
    s_stats.tx_ok[client]++;
    if (s_client[client].has_cbs) {
        if (s_client[client].cbs.tx_done_cb) {
            s_client[client].cbs.tx_done_cb(frame, ack, ack_info);
        }
    } else if (client == ESP_IEEE802154_MUX_ZB) {
        esp_ieee802154_transmit_done(frame, ack, ack_info);
    } else if (ack) {
        ieee802154_receive_handle_done(ack);
    }
}

static void IRAM_ATTR mux_dispatch_tx_failed(esp_ieee802154_mux_client_t client,
                                             const uint8_t *frame,
                                             esp_ieee802154_tx_error_t error)
{
    s_stats.tx_fail[client]++;
    if (s_client[client].has_cbs) {
        if (s_client[client].cbs.tx_failed_cb) {
            s_client[client].cbs.tx_failed_cb(frame, error);
        }
    } else if (client == ESP_IEEE802154_MUX_ZB) {
        esp_ieee802154_transmit_failed(frame, error);
    }
}

static void IRAM_ATTR mux_dispatch_ed_done(esp_ieee802154_mux_client_t client, int8_t power)
{
    if (s_client[client].has_cbs) {
        if (s_client[client].cbs.ed_done_cb) {
            s_client[client].cbs.ed_done_cb(power);
        }
    } else if (client == ESP_IEEE802154_MUX_ZB) {
        esp_ieee802154_energy_detect_done(power);
    }
}

static void mux_start_tx_locked(const mux_tx_req_t *req);
static void mux_schedule_work_from_isr(void);
static void mux_schedule_work_from_task(void);

/* Pops and starts the oldest queued TX (FIFO fairness). Must be called under
 * ieee802154_enter_critical() when !s_tx_active && !s_ed_active. Returns true
 * if a queued frame was started on hardware. */
static bool mux_try_pop_and_start_tx_locked(void)
{
    while (!s_tx_active && !s_ed_active && s_tx_q_count > 0 && s_enable_count > 0) {
        mux_tx_req_t req = s_tx_queue[s_tx_q_head];
        s_tx_queue[s_tx_q_head].valid = false;
        s_tx_q_head = (uint8_t)((s_tx_q_head + 1u) % MUX_CLIENT_N);
        s_tx_q_count--;

        if (!req.valid || !s_client[req.client].enabled) {
            continue;
        }
        uint8_t hw_ch = ieee802154_pib_get_channel();
        if (!mux_tx_channel_matches_hw(s_client[req.client].channel, hw_ch)) {
            s_stats.tx_dropped_offch[req.client]++;
            mux_dispatch_tx_failed(req.client, req.frame, ESP_IEEE802154_TX_ERR_CCA_BUSY);
            continue;
        }
        mux_start_tx_locked(&req);
        return true;
    }
    return false;
}

/* Dedicated high-priority worker: drains queued TX requests and deferred
 * virtual ED / off-channel TX fail notifications cleanly in task context AFTER
 * radio ISR next_operation() has completed. */
static void mux_worker_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        ieee802154_enter_critical();
        s_tx_drain_pending = false;
        s_virt_ed_pending  = false;

        /* 1. Deliver deferred virtualized energy-detect completions. */
        for (int i = 0; i < MUX_CLIENT_N; i++) {
            if (s_virt_ed[i].pending) {
                int8_t pwr = s_virt_ed[i].power;
                s_virt_ed[i].pending = false;
                mux_dispatch_ed_done((esp_ieee802154_mux_client_t)i, pwr);
            }
        }

        /* 2. Deliver deferred off-channel TX failures. */
        for (int i = 0; i < MUX_CLIENT_N; i++) {
            if (s_virt_tx_fail[i].pending) {
                const uint8_t *f = s_virt_tx_fail[i].frame;
                esp_ieee802154_tx_error_t e = s_virt_tx_fail[i].err;
                s_virt_tx_fail[i].pending = false;
                mux_dispatch_tx_failed((esp_ieee802154_mux_client_t)i, f, e);
            }
        }

        /* 3. Launch next queued TX if radio is no longer busy with TX or ED. */
        (void)mux_try_pop_and_start_tx_locked();

        ieee802154_exit_critical();
    }
}

static void IRAM_ATTR mux_schedule_work_from_isr(void)
{
    if (s_tx_drain_pending || !s_mux_task) {
        return;
    }
    s_tx_drain_pending = true;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_mux_task, &woken);
    if (woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

static void mux_schedule_work_from_task(void)
{
    if (s_tx_drain_pending || !s_mux_task) {
        return;
    }
    s_tx_drain_pending = true;
    xTaskNotifyGive(s_mux_task);
}

static void mux_schedule_work_auto(void)
{
    if (xPortInIsrContext()) {
        mux_schedule_work_from_isr();
    } else {
        mux_schedule_work_from_task();
    }
}

/* Must be called with ieee802154_enter_critical() held. */
static void mux_start_tx_locked(const mux_tx_req_t *req)
{
    s_tx_active = true;
    s_tx_owner  = req->client;
    s_tx_frame  = req->frame;

    /* Isolate HW TX encryption registers between stacks. */
    if (req->sec.valid && req->sec.frame == req->frame) {
        uint8_t key[IEEE802154_SECURITY_KEY_SIZE];
        uint8_t addr[IEEE802154_SECURITY_ADDR_SIZE];
        memcpy(key, req->sec.key, sizeof(key));
        memcpy(addr, req->sec.addr, sizeof(addr));
        ieee802154_transmit_security_config(req->sec.frame, key, addr);
    } else {
        ieee802154_sec_clear();
    }

    if (req->timed) {
        ieee802154_transmit_at(req->frame, req->cca, req->time);
    } else {
        /* Note: ieee802154_transmit() may synchronously invoke
         * ieee802154_mux_isr_transmit_failed() if RX is currently active. */
        ieee802154_transmit(req->frame, req->cca);
    }
}

static bool mux_enqueue_tx_locked(const mux_tx_req_t *req)
{
    /* Replace an existing queued entry for the same client if present. */
    for (uint8_t i = 0; i < s_tx_q_count; i++) {
        uint8_t idx = (uint8_t)((s_tx_q_head + i) % MUX_CLIENT_N);
        if (s_tx_queue[idx].valid && s_tx_queue[idx].client == req->client) {
            s_tx_queue[idx] = *req;
            s_stats.tx_queued[req->client]++;
            return true;
        }
    }
    if (s_tx_q_count >= MUX_CLIENT_N) {
        return false;
    }
    uint8_t tail = (uint8_t)((s_tx_q_head + s_tx_q_count) % MUX_CLIENT_N);
    s_tx_queue[tail] = *req;
    s_tx_q_count++;
    s_stats.tx_queued[req->client]++;
    return true;
}

/* ======================== Channel Policy & Stats ======================== */

void esp_ieee802154_mux_lock_channel(uint8_t channel)
{
    if (!ieee802154_is_valid_channel(channel)) {
        return;
    }
    ieee802154_enter_critical();
    s_locked_channel = channel;
    s_trans_old_ch   = 0;
    s_trans_new_ch   = 0;
    if (!s_survey_active && s_enable_count > 0) {
        ieee802154_pib_set_channel(channel);
    }
    ieee802154_exit_critical();
}

void esp_ieee802154_mux_unlock_channel(void)
{
    ieee802154_enter_critical();
    s_locked_channel = 0;
    s_trans_old_ch   = 0;
    s_trans_new_ch   = 0;
    ieee802154_exit_critical();
}

uint8_t esp_ieee802154_mux_get_locked_channel(void)
{
    return s_locked_channel;
}

void esp_ieee802154_mux_set_transition_channel(uint8_t old_ch, uint8_t new_ch)
{
    ieee802154_enter_critical();
    s_trans_old_ch = ieee802154_is_valid_channel(old_ch) ? old_ch : 0;
    s_trans_new_ch = ieee802154_is_valid_channel(new_ch) ? new_ch : 0;
    ieee802154_exit_critical();
}

void esp_ieee802154_mux_set_survey_mode(bool active, uint8_t home_channel)
{
    ieee802154_enter_critical();
    s_survey_active = active;
    if (active) {
        s_survey_home_ch = ieee802154_is_valid_channel(home_channel) ? home_channel : s_locked_channel;
    } else {
        uint8_t restore = ieee802154_is_valid_channel(home_channel) ? home_channel :
                          (s_locked_channel ? s_locked_channel : s_survey_home_ch);
        if (ieee802154_is_valid_channel(restore) && s_enable_count > 0) {
            ieee802154_pib_set_channel(restore);
            if (!s_tx_active && !s_ed_active &&
                (s_client[ESP_IEEE802154_MUX_OT].want_rx || s_client[ESP_IEEE802154_MUX_ZB].want_rx)) {
                ieee802154_receive();
            }
        }
        s_survey_home_ch = 0;
    }
    ieee802154_exit_critical();
}

void esp_ieee802154_mux_get_stats(esp_ieee802154_mux_stats_t *out)
{
    if (!out) {
        return;
    }
    ieee802154_enter_critical();
    *out = s_stats;
    out->locked_channel = s_locked_channel;
    out->hw_channel     = s_enable_count > 0 ? ieee802154_pib_get_channel() : 0;
    out->survey_active  = s_survey_active;
    ieee802154_exit_critical();
}

void IRAM_ATTR esp_ieee802154_mux_set_zb_ed_abort_mask(uint32_t abort_mask)
{
    s_zb_ed_abort_mask = abort_mask;
}

bool IRAM_ATTR esp_ieee802154_mux_ed_is_hw_active(void)
{
    return s_ed_active && s_ed_owner == ESP_IEEE802154_MUX_ZB;
}

/* ======================== Client-Indexed Radio API ======================== */

esp_err_t esp_ieee802154_mux_register_cb(esp_ieee802154_mux_client_t client,
                                         esp_ieee802154_event_cb_list_t cb_list)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");
    ieee802154_enter_critical();
    s_client[client].cbs     = cb_list;
    s_client[client].has_cbs = true;
    ieee802154_exit_critical();
    return ESP_OK;
}

esp_err_t esp_ieee802154_mux_unregister_cb(esp_ieee802154_mux_client_t client)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");
    ieee802154_enter_critical();
    memset(&s_client[client].cbs, 0, sizeof(s_client[client].cbs));
    s_client[client].has_cbs = false;
    ieee802154_exit_critical();
    return ESP_OK;
}

esp_err_t esp_ieee802154_mux_enable(esp_ieee802154_mux_client_t client)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");
    esp_err_t ret = ESP_OK;

    if (s_client[client].enabled) {
        return ESP_OK;
    }

    if (!s_mux_task) {
        BaseType_t ok = xTaskCreate(mux_worker_task, "i154_mux", MUX_WORKER_STACK,
                                    NULL, MUX_WORKER_PRIO, &s_mux_task);
        if (ok != pdPASS) {
            ESP_LOGE(IEEE802154_TAG, "Failed to create i154_mux worker task");
            return ESP_ERR_NO_MEM;
        }
    }

    if (s_enable_count == 0) {
        ieee802154_enable();
        ieee802154_rf_enable();
        esp_btbb_enable();
        ret = ieee802154_mac_init();
        if (ret != ESP_OK) {
            esp_btbb_disable();
            ieee802154_rf_disable();
            ieee802154_disable();
            return ret;
        }
        /* Start with clean multipan mask; each slot activates on enable/addr set. */
        ieee802154_ll_set_multipan_enable_mask(0);
    }

    ieee802154_enter_critical();
    s_client[client].enabled      = true;
    s_client[client].promiscuous  = false;
    s_client[client].rx_when_idle = true;
    s_client[client].want_rx      = false;
    s_client[client].tx_sec.valid = false;
    s_enable_count++;

    uint8_t mask = ieee802154_ll_get_multipan_enable_mask();
    ieee802154_ll_set_multipan_enable_mask((uint8_t)(mask | BIT(client)));

    if (s_locked_channel != 0 && !s_survey_active) {
        s_client[client].channel = s_locked_channel;
        ieee802154_pib_set_channel(s_locked_channel);
    } else if (s_client[client].channel == 0) {
        s_client[client].channel = ieee802154_pib_get_channel();
    }

    mux_sync_hw_flags_locked();
    ieee802154_exit_critical();
    return ESP_OK;
}

esp_err_t esp_ieee802154_mux_disable(esp_ieee802154_mux_client_t client)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");

    if (!s_client[client].enabled) {
        return ESP_OK;
    }

    ieee802154_enter_critical();
    s_client[client].enabled      = false;
    s_client[client].want_rx      = false;
    s_client[client].tx_sec.valid = false;
    s_virt_ed[client].pending     = false;
    s_virt_tx_fail[client].pending = false;

    /* Release any shared RX references still held by this client. */
    for (int i = 0; i < CONFIG_IEEE802154_RX_BUFFER_SIZE; i++) {
        if (s_shared_rx[i].frame && (s_shared_rx[i].ref_mask & BIT(client))) {
            s_shared_rx[i].ref_mask &= (uint8_t)~BIT(client);
            if (s_shared_rx[i].ref_mask == 0) {
                const uint8_t *f = s_shared_rx[i].frame;
                s_shared_rx[i].frame = NULL;
                ieee802154_receive_handle_done(f);
            }
        }
    }

    if (s_enable_count > 0) {
        s_enable_count--;
    }

    bool shutdown_hw = (s_enable_count == 0);
    if (!shutdown_hw) {
        uint8_t mask = ieee802154_ll_get_multipan_enable_mask();
        ieee802154_ll_set_multipan_enable_mask((uint8_t)(mask & ~BIT(client)));
        mux_sync_hw_flags_locked();
        uint8_t other = (uint8_t)(client ^ 1u);
        if (!s_client[other].want_rx && !s_tx_active && !s_ed_active && s_tx_q_count == 0) {
            ieee802154_sleep();
        }
    } else {
        s_tx_active  = false;
        s_tx_frame   = NULL;
        s_tx_q_count = 0;
        s_ed_active  = false;
    }
    ieee802154_exit_critical();

    if (shutdown_hw) {
        esp_btbb_disable();
        ieee802154_rf_disable();
        ieee802154_disable();
        return ieee802154_mac_deinit();
    }
    return ESP_OK;
}

esp_err_t esp_ieee802154_mux_set_channel(esp_ieee802154_mux_client_t client, uint8_t channel)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");
    assert(ieee802154_is_valid_channel(channel));

    ieee802154_enter_critical();
    s_client[client].channel = channel;
    if (mux_channel_should_apply_hw((uint8_t)client, channel, s_locked_channel,
                                    s_trans_old_ch, s_trans_new_ch, s_survey_active)) {
        ieee802154_pib_set_channel(channel);
    }
    ieee802154_exit_critical();
    return ESP_OK;
}

uint8_t esp_ieee802154_mux_get_channel(esp_ieee802154_mux_client_t client)
{
    if (!valid_client(client)) {
        return ieee802154_pib_get_channel();
    }
    return s_client[client].channel ? s_client[client].channel : ieee802154_pib_get_channel();
}

esp_err_t esp_ieee802154_mux_set_panid(esp_ieee802154_mux_client_t client, uint16_t panid)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");
    ieee802154_enter_critical();
    s_client[client].panid = panid;
    ieee802154_ll_set_multipan_panid((ieee802154_ll_multipan_index_t)client, panid);
    ieee802154_exit_critical();
    return ESP_OK;
}

uint16_t esp_ieee802154_mux_get_panid(esp_ieee802154_mux_client_t client)
{
    assert(valid_client(client));
    return ieee802154_ll_get_multipan_panid((ieee802154_ll_multipan_index_t)client);
}

esp_err_t esp_ieee802154_mux_set_short_address(esp_ieee802154_mux_client_t client, uint16_t short_address)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");
    ieee802154_enter_critical();
    ieee802154_ll_set_multipan_short_addr((ieee802154_ll_multipan_index_t)client, short_address);
    ieee802154_exit_critical();
    return ESP_OK;
}

uint16_t esp_ieee802154_mux_get_short_address(esp_ieee802154_mux_client_t client)
{
    assert(valid_client(client));
    return ieee802154_ll_get_multipan_short_addr((ieee802154_ll_multipan_index_t)client);
}

esp_err_t esp_ieee802154_mux_set_extended_address(esp_ieee802154_mux_client_t client, const uint8_t *ext_addr)
{
    ESP_RETURN_ON_FALSE(valid_client(client) && ext_addr != NULL, ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid arg");
    ieee802154_enter_critical();
    ieee802154_ll_set_multipan_ext_addr((ieee802154_ll_multipan_index_t)client, ext_addr);
    ieee802154_exit_critical();
    return ESP_OK;
}

esp_err_t esp_ieee802154_mux_get_extended_address(esp_ieee802154_mux_client_t client, uint8_t *ext_addr)
{
    ESP_RETURN_ON_FALSE(valid_client(client) && ext_addr != NULL, ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid arg");
    ieee802154_enter_critical();
    ieee802154_ll_get_multipan_ext_addr((ieee802154_ll_multipan_index_t)client, ext_addr);
    ieee802154_exit_critical();
    return ESP_OK;
}

esp_err_t esp_ieee802154_mux_set_pending_mode(esp_ieee802154_mux_client_t client,
                                              esp_ieee802154_pending_mode_t mode)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");
    ieee802154_enter_critical();
    ieee802154_pib_set_pending_mode((esp_ieee802154_multipan_index_t)client,
                                    (ieee802154_ll_pending_mode_t)mode);
    ieee802154_exit_critical();
    return ESP_OK;
}

esp_ieee802154_pending_mode_t esp_ieee802154_mux_get_pending_mode(esp_ieee802154_mux_client_t client)
{
    assert(valid_client(client));
    return (esp_ieee802154_pending_mode_t)ieee802154_pib_get_pending_mode((esp_ieee802154_multipan_index_t)client);
}

esp_err_t esp_ieee802154_mux_add_pending_addr(esp_ieee802154_mux_client_t client, const uint8_t *addr, bool is_short)
{
    ESP_RETURN_ON_FALSE(valid_client(client) && addr != NULL, ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid arg");
    ieee802154_enter_critical();
    esp_err_t err = ieee802154_add_pending_addr((esp_ieee802154_multipan_index_t)client, addr, is_short);
    ieee802154_exit_critical();
    return err;
}

esp_err_t esp_ieee802154_mux_clear_pending_addr(esp_ieee802154_mux_client_t client, const uint8_t *addr, bool is_short)
{
    ESP_RETURN_ON_FALSE(valid_client(client) && addr != NULL, ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid arg");
    ieee802154_enter_critical();
    esp_err_t err = ieee802154_clear_pending_addr((esp_ieee802154_multipan_index_t)client, addr, is_short);
    ieee802154_exit_critical();
    return err;
}

esp_err_t esp_ieee802154_mux_reset_pending_table(esp_ieee802154_mux_client_t client, bool is_short)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");
    ieee802154_enter_critical();
    ieee802154_reset_pending_table((esp_ieee802154_multipan_index_t)client, is_short);
    ieee802154_exit_critical();
    return ESP_OK;
}

esp_err_t esp_ieee802154_mux_set_promiscuous(esp_ieee802154_mux_client_t client, bool enable)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");
    ieee802154_enter_critical();
    s_client[client].promiscuous = enable;
    mux_sync_hw_flags_locked();
    ieee802154_exit_critical();
    return ESP_OK;
}

bool esp_ieee802154_mux_get_promiscuous(esp_ieee802154_mux_client_t client)
{
    assert(valid_client(client));
    return s_client[client].promiscuous;
}

esp_err_t esp_ieee802154_mux_set_rx_when_idle(esp_ieee802154_mux_client_t client, bool enable)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");
    ieee802154_enter_critical();
    s_client[client].rx_when_idle = enable;
    mux_sync_hw_flags_locked();
    ieee802154_exit_critical();
    return ESP_OK;
}

bool esp_ieee802154_mux_get_rx_when_idle(esp_ieee802154_mux_client_t client)
{
    assert(valid_client(client));
    return s_client[client].rx_when_idle;
}

esp_err_t esp_ieee802154_mux_set_coordinator(esp_ieee802154_mux_client_t client, bool enable)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");
    ieee802154_enter_critical();
    s_client[client].coordinator = enable;
    mux_sync_hw_flags_locked();
    ieee802154_exit_critical();
    return ESP_OK;
}

bool esp_ieee802154_mux_get_coordinator(esp_ieee802154_mux_client_t client)
{
    assert(valid_client(client));
    return s_client[client].coordinator;
}

esp_err_t IRAM_ATTR esp_ieee802154_mux_set_transmit_security(esp_ieee802154_mux_client_t client,
                                                             uint8_t *frame, uint8_t *key, uint8_t *addr)
{
    assert(valid_client(client));
    assert(frame != NULL && key != NULL && addr != NULL);

    /* When called from inside ot_radio_enh_ack_generator() during RX ISR,
     * configure hardware immediately for s_enh_ack_frame without clobbering
     * the client's pending normal-TX security state. */
    if (s_in_enh_ack_gen) {
        ieee802154_transmit_security_config(frame, key, addr);
        return ESP_OK;
    }

    ieee802154_enter_critical();
    s_client[client].tx_sec.valid = true;
    s_client[client].tx_sec.frame = frame;
    memcpy(s_client[client].tx_sec.key, key, IEEE802154_SECURITY_KEY_SIZE);
    memcpy(s_client[client].tx_sec.addr, addr, IEEE802154_SECURITY_ADDR_SIZE);
    ieee802154_exit_critical();
    return ESP_OK;
}

static esp_err_t mux_transmit_common(esp_ieee802154_mux_client_t client, const uint8_t *frame,
                                     bool cca, bool timed, uint32_t time)
{
    ESP_RETURN_ON_FALSE(valid_client(client) && frame != NULL && frame[0] <= 127,
                        ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid TX arg");

    ieee802154_enter_critical();
    if (!s_client[client].enabled) {
        ieee802154_exit_critical();
        return ESP_ERR_INVALID_STATE;
    }

    /* Calling transmit() cancels this client's own in-flight ED scan (matches
     * stock driver behavior and radio_ed.c's give-up recovery path). */
    if (s_ed_active && s_ed_owner == client) {
        s_ed_active = false;
    }

    /* Consume this client's staged TX security configuration (if any). */
    mux_tx_sec_t sec = s_client[client].tx_sec;
    s_client[client].tx_sec.valid = false;

    uint8_t hw_ch = ieee802154_pib_get_channel();
    if (!mux_tx_channel_matches_hw(s_client[client].channel, hw_ch)) {
        /* Client is virtually tuned to a non-hardware channel (e.g. OT TX
         * while ZB surveys, or an off-channel active scan probe while locked).
         * Defer TX_ERR_CCA_BUSY so the stack backs off and retries cleanly. */
        s_stats.tx_dropped_offch[client]++;
        s_virt_tx_fail[client].pending = true;
        s_virt_tx_fail[client].frame   = frame;
        s_virt_tx_fail[client].err     = ESP_IEEE802154_TX_ERR_CCA_BUSY;
        mux_schedule_work_auto();
        ieee802154_exit_critical();
        return ESP_OK;
    }

    mux_tx_req_t req = {
        .valid  = true,
        .client = client,
        .frame  = frame,
        .cca    = cca,
        .timed  = timed,
        .time   = time,
        .sec    = sec,
    };

    /* FIFO fairness: if the radio is idle and an earlier frame from either
     * stack is already queued waiting for the worker task, start that oldest
     * queued frame first so a busy Zigbee fan-out never starves Thread. */
    if (!s_tx_active && !s_ed_active && s_tx_q_count > 0) {
        (void)mux_try_pop_and_start_tx_locked();
    }

    if (s_tx_active || s_ed_active) {
        if (!mux_enqueue_tx_locked(&req)) {
            s_virt_tx_fail[client].pending = true;
            s_virt_tx_fail[client].frame   = frame;
            s_virt_tx_fail[client].err     = ESP_IEEE802154_TX_ERR_CCA_BUSY;
            mux_schedule_work_auto();
        }
        ieee802154_exit_critical();
        return ESP_OK;
    }

    mux_start_tx_locked(&req);
    ieee802154_exit_critical();
    return ESP_OK;
}

esp_err_t esp_ieee802154_mux_transmit(esp_ieee802154_mux_client_t client, const uint8_t *frame, bool cca)
{
    return mux_transmit_common(client, frame, cca, false, 0);
}

esp_err_t esp_ieee802154_mux_transmit_at(esp_ieee802154_mux_client_t client, const uint8_t *frame,
                                         bool cca, uint32_t time)
{
    return mux_transmit_common(client, frame, cca, true, time);
}

esp_err_t esp_ieee802154_mux_receive(esp_ieee802154_mux_client_t client)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");

    ieee802154_enter_critical();
    if (!s_client[client].enabled) {
        ieee802154_exit_critical();
        return ESP_ERR_INVALID_STATE;
    }
    s_client[client].want_rx = true;
    if (s_ed_active && s_ed_owner == client) {
        /* Calling receive() cancels this client's own in-flight ED scan. */
        s_ed_active = false;
    }
    /* Never clobber an active TX or ED owned by the other client! Once that
     * operation finishes, esp_ieee802154_dev.c's next_operation() automatically
     * re-enters RX because rx_when_idle is true. */
    if (s_tx_active || s_ed_active) {
        ieee802154_exit_critical();
        return ESP_OK;
    }
    esp_err_t err = ieee802154_receive();
    ieee802154_exit_critical();
    return err;
}

esp_err_t esp_ieee802154_mux_receive_at(esp_ieee802154_mux_client_t client, uint32_t time, uint32_t duration)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");

    ieee802154_enter_critical();
    if (!s_client[client].enabled) {
        ieee802154_exit_critical();
        return ESP_ERR_INVALID_STATE;
    }
    s_client[client].want_rx = true;
    /* When the other client is also enabled (always-on RX coordinator/FTD),
     * the radio is already continuously receiving on the shared channel;
     * do not stop RX or arm a timed sleep window that would deafen the peer. */
    if (s_enable_count > 1) {
        if (!s_tx_active && !s_ed_active) {
            ieee802154_receive();
        }
        ieee802154_exit_critical();
        return ESP_OK;
    }
    esp_err_t err = ieee802154_receive_at(time, duration);
    ieee802154_exit_critical();
    return err;
}

esp_err_t esp_ieee802154_mux_sleep(esp_ieee802154_mux_client_t client)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");

    ieee802154_enter_critical();
    s_client[client].want_rx = false;
    if (s_ed_active && s_ed_owner == client) {
        s_ed_active = false;
    }

    /* Only put hardware to sleep if NO other enabled client needs RX/TX/ED. */
    uint8_t other = (uint8_t)(client ^ 1u);
    if ((s_client[other].enabled && (s_client[other].want_rx || s_client[other].rx_when_idle)) ||
        s_tx_active || s_ed_active || s_tx_q_count > 0) {
        ieee802154_exit_critical();
        return ESP_OK;
    }
    esp_err_t err = ieee802154_sleep();
    ieee802154_exit_critical();
    return err;
}

esp_err_t esp_ieee802154_mux_energy_detect(esp_ieee802154_mux_client_t client, uint32_t duration)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");

    ieee802154_enter_critical();
    if (!s_client[client].enabled) {
        ieee802154_exit_critical();
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t hw_ch = ieee802154_pib_get_channel();
    bool ch_ok    = mux_tx_channel_matches_hw(s_client[client].channel, hw_ch);
    bool hw_busy  = s_tx_active || s_ed_active;

    if (client == ESP_IEEE802154_MUX_ZB) {
        /* Never fake a survey reading when OpenThread is briefly mid-TX: tell
         * radio_ed.c the radio is busy so it leaves ED_ABORTS off (avoiding
         * TX_CCA asserts) and retries a real hardware ED scan on the next tick. */
        if (ch_ok && hw_busy) {
            ieee802154_exit_critical();
            return ESP_ERR_INVALID_STATE;
        }
        if (!ch_ok) {
            /* Off-channel Zigbee ED while locked (not in survey mode): report
             * INT8_MIN (ED_NO_READING) so survey_ed_cb never stores a fake dBm. */
            s_stats.ed_virtualized[client]++;
            s_virt_ed[client].pending = true;
            s_virt_ed[client].power   = INT8_MIN;
            s_virt_ed_pending = true;
            mux_schedule_work_auto();
            ieee802154_exit_critical();
            return ESP_OK;
        }
    } else if (hw_busy || !ch_ok || s_survey_active) {
        /* Never let OpenThread hijack a Zigbee channel survey or run an
         * off-channel hardware ED scan while locked. Virtualize so OT prefers
         * the locked channel. */
        s_stats.ed_virtualized[client]++;
        s_virt_ed[client].pending = true;
        s_virt_ed[client].power   = (s_locked_channel != 0 && s_client[client].channel == s_locked_channel)
                                    ? -90 : -10;
        s_virt_ed_pending = true;
        mux_schedule_work_auto();
        ieee802154_exit_critical();
        return ESP_OK;
    }

    s_ed_active = true;
    s_ed_owner  = client;
    if (client == ESP_IEEE802154_MUX_ZB && s_zb_ed_abort_mask != 0) {
        /* Enable ED abort events atomically under the radio spinlock ONLY right
         * before starting a genuine hardware ED scan (never during peer TX_CCA). */
        ieee802154_ll_enable_rx_abort_events(s_zb_ed_abort_mask);
    }
    esp_err_t err = ieee802154_energy_detect(duration);
    if (err != ESP_OK) {
        s_ed_active = false;
        if (client == ESP_IEEE802154_MUX_ZB && s_zb_ed_abort_mask != 0) {
            ieee802154_ll_disable_rx_abort_events(s_zb_ed_abort_mask);
        }
    }
    ieee802154_exit_critical();
    return err;
}

esp_err_t IRAM_ATTR esp_ieee802154_mux_receive_handle_done(esp_ieee802154_mux_client_t client,
                                                           const uint8_t *frame)
{
    if (!valid_client(client) || !frame) {
        return ESP_FAIL;
    }

    ieee802154_enter_critical();
    for (int i = 0; i < CONFIG_IEEE802154_RX_BUFFER_SIZE; i++) {
        if (s_shared_rx[i].frame == frame) {
            s_shared_rx[i].ref_mask &= (uint8_t)~BIT(client);
            if (s_shared_rx[i].ref_mask == 0) {
                s_shared_rx[i].frame = NULL;
                esp_err_t err = ieee802154_receive_handle_done(frame);
                ieee802154_exit_critical();
                return err;
            }
            ieee802154_exit_critical();
            return ESP_OK;
        }
    }
    esp_err_t err = ieee802154_receive_handle_done(frame);
    ieee802154_exit_critical();
    return err;
}

esp_ieee802154_state_t esp_ieee802154_mux_get_state(esp_ieee802154_mux_client_t client)
{
    if (!valid_client(client) || !s_client[client].enabled) {
        return ESP_IEEE802154_RADIO_DISABLE;
    }

    ieee802154_enter_critical();
    if (s_tx_active && s_tx_owner == client) {
        ieee802154_exit_critical();
        return ESP_IEEE802154_RADIO_TRANSMIT;
    }
    if (!s_client[client].want_rx && !s_client[client].rx_when_idle) {
        ieee802154_exit_critical();
        return ESP_IEEE802154_RADIO_SLEEP;
    }
    ieee802154_state_t hw = ieee802154_get_state();
    ieee802154_exit_critical();

    switch (hw) {
    case IEEE802154_STATE_DISABLE:
        return ESP_IEEE802154_RADIO_DISABLE;
    case IEEE802154_STATE_IDLE:
        return ESP_IEEE802154_RADIO_IDLE;
    case IEEE802154_STATE_SLEEP:
        return ESP_IEEE802154_RADIO_SLEEP;
    case IEEE802154_STATE_RX:
    case IEEE802154_STATE_TX_ACK:
    case IEEE802154_STATE_TX_ENH_ACK:
    case IEEE802154_STATE_ED:
    case IEEE802154_STATE_TX_CCA:
    case IEEE802154_STATE_CCA:
    case IEEE802154_STATE_TX:
    case IEEE802154_STATE_TEST_TX:
    case IEEE802154_STATE_RX_ACK:
        /* If the OTHER client is transmitting, report RECEIVE to this client. */
        return ESP_IEEE802154_RADIO_RECEIVE;
    default:
        return ESP_IEEE802154_RADIO_IDLE;
    }
}

/* ======================== Internal ISR Dispatchers ======================== */

void IRAM_ATTR ieee802154_mux_isr_receive_done(uint8_t *data, esp_ieee802154_frame_info_t *frame_info)
{
    uint16_t pan = MUX_PAN_BROADCAST;
    bool has_pan = false;
    bool is_beacon = false;
    uint8_t mpf = ESP_IEEE802154_MULTIPAN_MAX;

#if CONFIG_IEEE802154_MULTI_PAN_ENABLE
    if (frame_info) {
        mpf = (uint8_t)frame_info->mpf_index;
    }
#endif
    if (mpf >= MUX_CLIENT_N) {
        mux_parse_frame_pan(data, &pan, &has_pan, &is_beacon);
    }

    const uint16_t pans[MUX_CLIENT_N] = {
        s_client[ESP_IEEE802154_MUX_OT].panid,
        s_client[ESP_IEEE802154_MUX_ZB].panid,
    };
    const bool en[MUX_CLIENT_N] = {
        s_client[ESP_IEEE802154_MUX_OT].enabled,
        s_client[ESP_IEEE802154_MUX_ZB].enabled,
    };
    const bool prom[MUX_CLIENT_N] = {
        s_client[ESP_IEEE802154_MUX_OT].promiscuous,
        s_client[ESP_IEEE802154_MUX_ZB].promiscuous,
    };

    uint8_t target_mask = mux_route_rx_mask(mpf, has_pan, pan, is_beacon, pans, en, prom);

    /* During a Zigbee channel survey off-channel, never leak foreign-channel
     * frames into OpenThread. */
    if (s_survey_active && frame_info && s_survey_home_ch != 0 &&
        frame_info->channel != s_survey_home_ch) {
        target_mask &= (uint8_t)~BIT(ESP_IEEE802154_MUX_OT);
    }

    if (target_mask == 0) {
        ieee802154_receive_handle_done(data);
        return;
    }

    bool shared = (target_mask == (BIT(ESP_IEEE802154_MUX_OT) | BIT(ESP_IEEE802154_MUX_ZB)));
    if (shared) {
        int slot = -1;
        for (int i = 0; i < CONFIG_IEEE802154_RX_BUFFER_SIZE; i++) {
            if (s_shared_rx[i].frame == NULL) {
                slot = i;
                break;
            }
        }
        if (slot >= 0) {
            s_shared_rx[slot].frame    = data;
            s_shared_rx[slot].ref_mask = target_mask;
            s_stats.rx_shared++;
        } else {
            /* Table unexpectedly full: fall back to Zigbee only rather than leak. */
            target_mask = BIT(ESP_IEEE802154_MUX_ZB);
        }
    }

    if (target_mask & BIT(ESP_IEEE802154_MUX_OT)) {
        s_stats.rx_routed[ESP_IEEE802154_MUX_OT]++;
        if (s_client[ESP_IEEE802154_MUX_OT].has_cbs && s_client[ESP_IEEE802154_MUX_OT].cbs.rx_done_cb) {
            s_client[ESP_IEEE802154_MUX_OT].cbs.rx_done_cb(data, frame_info);
        } else {
            esp_ieee802154_mux_receive_handle_done(ESP_IEEE802154_MUX_OT, data);
        }
    }

    if (target_mask & BIT(ESP_IEEE802154_MUX_ZB)) {
        s_stats.rx_routed[ESP_IEEE802154_MUX_ZB]++;
        if (s_client[ESP_IEEE802154_MUX_ZB].has_cbs) {
            if (s_client[ESP_IEEE802154_MUX_ZB].cbs.rx_done_cb) {
                s_client[ESP_IEEE802154_MUX_ZB].cbs.rx_done_cb(data, frame_info);
            } else {
                esp_ieee802154_mux_receive_handle_done(ESP_IEEE802154_MUX_ZB, data);
            }
        } else {
            esp_ieee802154_receive_done(data, frame_info);
        }
    }
}

void IRAM_ATTR ieee802154_mux_isr_receive_sfd_done(void)
{
    if (s_client[ESP_IEEE802154_MUX_OT].enabled && s_client[ESP_IEEE802154_MUX_OT].has_cbs &&
        s_client[ESP_IEEE802154_MUX_OT].cbs.rx_sfd_done_cb) {
        s_client[ESP_IEEE802154_MUX_OT].cbs.rx_sfd_done_cb();
    }
    if (s_client[ESP_IEEE802154_MUX_ZB].enabled) {
        if (s_client[ESP_IEEE802154_MUX_ZB].has_cbs) {
            if (s_client[ESP_IEEE802154_MUX_ZB].cbs.rx_sfd_done_cb) {
                s_client[ESP_IEEE802154_MUX_ZB].cbs.rx_sfd_done_cb();
            }
        } else {
            esp_ieee802154_receive_sfd_done();
        }
    }
}

void IRAM_ATTR ieee802154_mux_isr_transmit_done(const uint8_t *frame, const uint8_t *ack,
                                                esp_ieee802154_frame_info_t *ack_frame_info)
{
    if (!s_tx_active) {
        if (ack) {
            ieee802154_receive_handle_done(ack);
        }
        return;
    }

    esp_ieee802154_mux_client_t owner = s_tx_owner;
    s_tx_active = false;
    s_tx_frame  = NULL;

    mux_dispatch_tx_done(owner, frame, ack, ack_frame_info);

    if (s_tx_q_count > 0) {
        mux_schedule_work_auto();
    }
}

void IRAM_ATTR ieee802154_mux_isr_transmit_failed(const uint8_t *frame, esp_ieee802154_tx_error_t error)
{
    if (!s_tx_active) {
        return;
    }

    esp_ieee802154_mux_client_t owner = s_tx_owner;
    s_tx_active = false;
    s_tx_frame  = NULL;

    mux_dispatch_tx_failed(owner, frame, error);

    if (s_tx_q_count > 0) {
        mux_schedule_work_auto();
    }
}

void IRAM_ATTR ieee802154_mux_isr_transmit_sfd_done(uint8_t *frame)
{
    /* Enh-ACK SFD belongs to OpenThread (note: ot_radio_transmit_sfd_done
     * asserts frame == &s_transmit_psdu || frame == s_enhack, so NEVER pass
     * Zigbee TX or normal auto-ACK SFDs to OpenThread!). */
    if (ieee802154_get_state() == IEEE802154_STATE_TX_ENH_ACK ||
        (s_last_enhack_buf != NULL && frame == s_last_enhack_buf)) {
        if (s_client[ESP_IEEE802154_MUX_OT].has_cbs &&
            s_client[ESP_IEEE802154_MUX_OT].cbs.tx_sfd_done_cb) {
            s_client[ESP_IEEE802154_MUX_OT].cbs.tx_sfd_done_cb(frame);
        }
        return;
    }

    if (!s_tx_active) {
        /* Normal HW auto-ACK SFD (ZB-81); only notify ZB if enabled. */
        if (s_client[ESP_IEEE802154_MUX_ZB].enabled && !s_client[ESP_IEEE802154_MUX_ZB].has_cbs) {
            esp_ieee802154_transmit_sfd_done(frame);
        }
        return;
    }

    if (s_tx_owner == ESP_IEEE802154_MUX_OT) {
        if (s_client[ESP_IEEE802154_MUX_OT].has_cbs &&
            s_client[ESP_IEEE802154_MUX_OT].cbs.tx_sfd_done_cb) {
            s_client[ESP_IEEE802154_MUX_OT].cbs.tx_sfd_done_cb(frame);
        }
    } else {
        if (s_client[ESP_IEEE802154_MUX_ZB].has_cbs) {
            if (s_client[ESP_IEEE802154_MUX_ZB].cbs.tx_sfd_done_cb) {
                s_client[ESP_IEEE802154_MUX_ZB].cbs.tx_sfd_done_cb(frame);
            }
        } else {
            esp_ieee802154_transmit_sfd_done(frame);
        }
    }
}

void IRAM_ATTR ieee802154_mux_isr_energy_detect_done(int8_t power)
{
    if (!s_ed_active) {
        return;
    }

    esp_ieee802154_mux_client_t owner = s_ed_owner;
    s_ed_active = false;

    mux_dispatch_ed_done(owner, power);

    if (s_tx_q_count > 0) {
        mux_schedule_work_auto();
    }
}

void IRAM_ATTR ieee802154_mux_isr_ed_failed(uint16_t error)
{
    (void)error;
    if (!s_ed_active) {
        return;
    }
    esp_ieee802154_mux_client_t owner = s_ed_owner;
    s_ed_active = false;

    /* Zigbee's radio_ed.c watch handles Zigbee ED retries; OpenThread expects
     * an energy-scan-done callback to unblock its scan state machine. */
    if (owner == ESP_IEEE802154_MUX_OT) {
        mux_dispatch_ed_done(owner, -90);
    }
    if (s_tx_q_count > 0) {
        mux_schedule_work_auto();
    }
}

esp_err_t IRAM_ATTR ieee802154_mux_isr_enh_ack_generator(uint8_t *frame,
                                                         esp_ieee802154_frame_info_t *frame_info,
                                                         uint8_t *enhack_frame)
{
    /* Only IEEE 802.15.4-2015 frames (Thread 1.2+) require SW Enh-ACK.
     * Route to OpenThread if enabled and frame belongs to OT (or broadcast). */
    if (!s_client[ESP_IEEE802154_MUX_OT].enabled ||
        !s_client[ESP_IEEE802154_MUX_OT].has_cbs ||
        !s_client[ESP_IEEE802154_MUX_OT].cbs.enh_ack_generator_cb) {
        return ESP_FAIL;
    }
#if CONFIG_IEEE802154_MULTI_PAN_ENABLE
    if (frame_info && frame_info->mpf_index == ESP_IEEE802154_MULTIPAN_1) {
        /* Explicitly addressed to Zigbee slot — never send a Thread Enh-ACK. */
        return ESP_FAIL;
    }
#endif

    s_in_enh_ack_gen   = true;
    s_last_enhack_buf  = enhack_frame;
    esp_err_t err = s_client[ESP_IEEE802154_MUX_OT].cbs.enh_ack_generator_cb(frame, frame_info, enhack_frame);
    s_in_enh_ack_gen   = false;
    return err;
}

#endif /* !ZBC_HOST_TEST */
