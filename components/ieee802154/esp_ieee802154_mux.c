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
 *   - A waiting TX frame is NEVER started inside ieee802154_mux_isr_transmit_*
 *     because esp_ieee802154_dev.c runs next_operation() -> enable_rx() at the
 *     end of ieee802154_isr(). Instead, the ISR wakes a dedicated high-priority
 *     worker task ("i154_mux") via vTaskNotifyGiveFromISR(), which starts the
 *     next waiting TX cleanly in task context without starving behind low-prio
 *     tasks or sharing the 2 KiB Tmr Svc stack.
 *   - The radio does one thing at a time, for one client: a TX (s_tx_active) or
 *     an energy scan (s_ed_active). mux_ed_start_locked() and mux_ed_ended()
 *     are the only places a scan begins and ends.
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

/* Whose waiting frame the radio takes next. A client has one frame waiting at
 * most, so the order of two is all there is to keep: the one that asked first
 * goes first, and a busy Zigbee fan-out never starves Thread. While anyone
 * waits, `first` is one of those waiting. */
typedef struct {
    uint8_t waiting;    /* bit per client */
    uint8_t first;
} mux_turns_t;

/* A client already waiting keeps its turn. */
static void mux_turns_join(mux_turns_t *t, uint8_t client)
{
    if (!t->waiting) {
        t->first = client;
    }
    t->waiting |= (uint8_t)(1u << client);
}

static void mux_turns_leave(mux_turns_t *t, uint8_t client)
{
    t->waiting &= (uint8_t)~(1u << client);
    t->first = (uint8_t)(client ^ 1u);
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
    const uint8_t *frame;
    bool          cca;
    bool          timed;
    uint32_t      time;
    mux_tx_sec_t  sec;
} mux_tx_req_t;

typedef struct {
    bool                           enabled;
    bool                           want_rx;
    bool                           promiscuous;
    bool                           rx_when_idle;
    bool                           coordinator;
    uint8_t                        channel;
    uint16_t                       panid;
    esp_ieee802154_event_cb_list_t cbs;         /* NULL: not interested in that event */
    mux_tx_sec_t                   tx_sec;      /* staged for the next frame it sends */
    mux_tx_req_t                   tx_wait;     /* its frame waiting for the radio, while in s_tx_turns */

    /* Answers the worker gives, because giving them from inside the client's own
     * call would re-enter its stack. */
    const uint8_t                  *tx_refused; /* report this frame as TX_ERR_CCA_BUSY */
    bool                           ed_answered; /* report ed_power as a scan's reading */
    int8_t                         ed_power;
} mux_client_t;

typedef struct {
    const uint8_t *frame;
    uint8_t       ref_mask;
} mux_shared_rx_t;

/* esp-zigbee-lib registers no callbacks: it defines the driver's own event
 * functions. Naming them here keeps the link's --wrap hooks on them in effect
 * (main/radio_ed.c, main/radio_coex.c). No Enh-ACK generator: that is
 * OpenThread's alone, see ieee802154_mux_isr_enh_ack_generator(). */
#define MUX_ZB_EVENT_FUNCTIONS {                            \
        .rx_done_cb     = esp_ieee802154_receive_done,      \
        .rx_sfd_done_cb = esp_ieee802154_receive_sfd_done,  \
        .tx_done_cb     = esp_ieee802154_transmit_done,     \
        .tx_failed_cb   = esp_ieee802154_transmit_failed,   \
        .tx_sfd_done_cb = esp_ieee802154_transmit_sfd_done, \
        .ed_done_cb     = esp_ieee802154_energy_detect_done, \
    }

static mux_client_t s_client[MUX_CLIENT_N] = {
    [ESP_IEEE802154_MUX_OT] = { .panid = MUX_PAN_BROADCAST },
    [ESP_IEEE802154_MUX_ZB] = { .panid = MUX_PAN_BROADCAST, .cbs = MUX_ZB_EVENT_FUNCTIONS },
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
static mux_turns_t                 s_tx_turns;

/* Enh-ACK generation state (tracks HW TX_SFD_DONE ownership for Enh-ACKs). */
static bool          s_in_enh_ack_gen   = false;
static const uint8_t *s_last_enhack_buf = NULL;

/* Energy detect arbitration state. */
static bool                        s_ed_active = false;
static esp_ieee802154_mux_client_t s_ed_owner  = ESP_IEEE802154_MUX_ZB;

/* The two ways the radio ends a scan early. The driver enables neither event,
 * so either one would end the scan in the hardware with no interrupt at all.
 * They are on while a scan runs and only then: the driver asserts on one
 * arriving in any other state, a TX with CCA included. */
#define MUX_ED_ABORTS (BIT(IEEE802154_RX_ABORT_BY_ED_ABORT - 1) | BIT(IEEE802154_RX_ABORT_BY_ED_COEX_REJECT - 1))

/* Dedicated high-priority worker task for waiting TX & deferred answers. */
#define MUX_WORKER_PRIO   18
#define MUX_WORKER_STACK  2048    /* 0.5 KB used */
static TaskHandle_t s_mux_task     = NULL;
static bool         s_work_pending = false;

/* Shared RX buffer reference table (only populated for 2-client fan-out). */
static mux_shared_rx_t s_shared_rx[CONFIG_IEEE802154_RX_BUFFER_SIZE];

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

static void IRAM_ATTR mux_dispatch_tx_failed(esp_ieee802154_mux_client_t client,
                                             const uint8_t *frame,
                                             esp_ieee802154_tx_error_t error)
{
    s_stats.tx_fail[client]++;
    if (s_client[client].cbs.tx_failed_cb) {
        s_client[client].cbs.tx_failed_cb(frame, error);
    }
}

static void IRAM_ATTR mux_dispatch_ed_done(esp_ieee802154_mux_client_t client, int8_t power)
{
    if (s_client[client].cbs.ed_done_cb) {
        s_client[client].cbs.ed_done_cb(power);
    }
}

/* Wakes the worker, from a task or from the radio ISR. */
static void IRAM_ATTR mux_schedule_work(void)
{
    if (s_work_pending || !s_mux_task) {
        return;
    }
    s_work_pending = true;
    if (xPortInIsrContext()) {
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(s_mux_task, &woken);
        if (woken == pdTRUE) {
            portYIELD_FROM_ISR();
        }
    } else {
        xTaskNotifyGive(s_mux_task);
    }
}

/* A TX or a scan is over: let the worker start a frame that waited for it. */
static void IRAM_ATTR mux_radio_freed(void)
{
    if (s_tx_turns.waiting) {
        mux_schedule_work();
    }
}

/* Everything below named *_locked runs under ieee802154_enter_critical(). */

/* Whether the radio is on the channel this client believes it is on. Not so
 * while Zigbee surveys, or when the client picked a channel the lock refused. */
static bool mux_on_channel_locked(esp_ieee802154_mux_client_t client)
{
    return mux_tx_channel_matches_hw(s_client[client].channel, ieee802154_pib_get_channel());
}

/* The client's stack backs off and tries again, as for a busy channel. */
static void mux_refuse_tx_locked(esp_ieee802154_mux_client_t client, const uint8_t *frame)
{
    s_client[client].tx_refused = frame;
    mux_schedule_work();
}

static void mux_answer_ed_locked(esp_ieee802154_mux_client_t client, int8_t power)
{
    s_client[client].ed_power    = power;
    s_client[client].ed_answered = true;
    mux_schedule_work();
}

static void IRAM_ATTR mux_ed_ended(void)
{
    s_ed_active = false;
    ieee802154_ll_disable_rx_abort_events(MUX_ED_ABORTS);
    mux_radio_freed();
}

static esp_err_t mux_ed_start_locked(esp_ieee802154_mux_client_t client, uint32_t duration)
{
    s_ed_active = true;
    s_ed_owner  = client;
    ieee802154_ll_enable_rx_abort_events(MUX_ED_ABORTS);
    esp_err_t err = ieee802154_energy_detect(duration);
    if (err != ESP_OK) {
        mux_ed_ended();
    }
    return err;
}

/* Anything else a client asks of the radio ends its own scan, silently, as in
 * the stock driver - a new scan included, which is how radio_ed.c replaces one
 * that never finished. The radio goes back to receiving at once, so that it is
 * never left in a scan nobody is told about. */
static void mux_ed_cancel_own_locked(esp_ieee802154_mux_client_t client)
{
    if (s_ed_active && s_ed_owner == client) {
        mux_ed_ended();
        (void)ieee802154_receive();
    }
}

static void mux_start_tx_locked(esp_ieee802154_mux_client_t client, mux_tx_req_t *req)
{
    s_tx_active = true;
    s_tx_owner  = client;

    /* Isolate HW TX encryption registers between stacks. */
    if (req->sec.valid && req->sec.frame == req->frame) {
        ieee802154_transmit_security_config(req->sec.frame, req->sec.key, req->sec.addr);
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

/* Starts the frame that has waited longest, if the radio has nothing to do. */
static void mux_start_waiting_tx_locked(void)
{
    while (s_tx_turns.waiting && !s_tx_active && !s_ed_active) {
        const esp_ieee802154_mux_client_t client = (esp_ieee802154_mux_client_t)s_tx_turns.first;
        mux_turns_leave(&s_tx_turns, (uint8_t)client);
        if (mux_on_channel_locked(client)) {
            mux_start_tx_locked(client, &s_client[client].tx_wait);
        } else {
            mux_dispatch_tx_failed(client, s_client[client].tx_wait.frame, ESP_IEEE802154_TX_ERR_CCA_BUSY);
        }
    }
}

/* Dedicated high-priority worker: gives deferred answers and starts waiting TX
 * cleanly in task context AFTER radio ISR next_operation() has completed. */
static void mux_worker_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        ieee802154_enter_critical();
        s_work_pending = false;

        for (int i = 0; i < MUX_CLIENT_N; i++) {
            mux_client_t *c = &s_client[i];
            if (c->ed_answered) {
                c->ed_answered = false;
                mux_dispatch_ed_done((esp_ieee802154_mux_client_t)i, c->ed_power);
            }
            if (c->tx_refused) {
                const uint8_t *frame = c->tx_refused;
                c->tx_refused        = NULL;
                mux_dispatch_tx_failed((esp_ieee802154_mux_client_t)i, frame, ESP_IEEE802154_TX_ERR_CCA_BUSY);
            }
        }
        mux_start_waiting_tx_locked();

        ieee802154_exit_critical();
    }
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
    s_client[client].cbs = cb_list;
    ieee802154_exit_critical();
    return ESP_OK;
}

esp_err_t esp_ieee802154_mux_unregister_cb(esp_ieee802154_mux_client_t client)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");
    ieee802154_enter_critical();
    s_client[client].cbs = client == ESP_IEEE802154_MUX_ZB ? (esp_ieee802154_event_cb_list_t)MUX_ZB_EVENT_FUNCTIONS
                                                           : (esp_ieee802154_event_cb_list_t){ 0 };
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

/* One client is done with a frame both were given; the last one frees it. */
static esp_err_t IRAM_ATTR mux_release_shared_rx_locked(mux_shared_rx_t *rx, esp_ieee802154_mux_client_t client)
{
    rx->ref_mask &= (uint8_t)~BIT(client);
    if (rx->ref_mask) {
        return ESP_OK;
    }
    const uint8_t *frame = rx->frame;
    rx->frame            = NULL;
    return ieee802154_receive_handle_done(frame);
}

esp_err_t esp_ieee802154_mux_disable(esp_ieee802154_mux_client_t client)
{
    ESP_RETURN_ON_FALSE(valid_client(client), ESP_ERR_INVALID_ARG, IEEE802154_TAG, "Invalid mux client");

    if (!s_client[client].enabled) {
        return ESP_OK;
    }

    ieee802154_enter_critical();
    mux_ed_cancel_own_locked(client);
    mux_turns_leave(&s_tx_turns, (uint8_t)client);
    s_client[client].enabled      = false;
    s_client[client].want_rx      = false;
    s_client[client].tx_sec.valid = false;
    s_client[client].tx_refused   = NULL;
    s_client[client].ed_answered  = false;

    /* Release any shared RX references still held by this client. */
    for (int i = 0; i < CONFIG_IEEE802154_RX_BUFFER_SIZE; i++) {
        if (s_shared_rx[i].frame && (s_shared_rx[i].ref_mask & BIT(client))) {
            (void)mux_release_shared_rx_locked(&s_shared_rx[i], client);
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
        if (!s_client[other].want_rx && !s_tx_active && !s_ed_active && !s_tx_turns.waiting) {
            ieee802154_sleep();
        }
    } else {
        s_tx_active = false;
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

    mux_ed_cancel_own_locked(client);

    /* Consume this client's staged TX security configuration (if any). */
    const mux_tx_sec_t sec = s_client[client].tx_sec;
    s_client[client].tx_sec.valid = false;

    if (!mux_on_channel_locked(client)) {
        mux_refuse_tx_locked(client, frame);
        ieee802154_exit_critical();
        return ESP_OK;
    }

    /* A frame that already waits goes first, this client's own included: only
     * one that the radio still has no time for is replaced by the new one. */
    mux_start_waiting_tx_locked();
    s_client[client].tx_wait = (mux_tx_req_t) {
        .frame = frame,
        .cca   = cca,
        .timed = timed,
        .time  = time,
        .sec   = sec,
    };
    mux_turns_join(&s_tx_turns, (uint8_t)client);
    mux_start_waiting_tx_locked();
    if (s_tx_turns.waiting & BIT(client)) {
        s_stats.tx_queued[client]++;
    }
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
    mux_ed_cancel_own_locked(client);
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
    mux_ed_cancel_own_locked(client);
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
    mux_ed_cancel_own_locked(client);

    /* Only put hardware to sleep if NO other enabled client needs RX/TX/ED. */
    uint8_t other = (uint8_t)(client ^ 1u);
    if ((s_client[other].enabled && (s_client[other].want_rx || s_client[other].rx_when_idle)) ||
        s_tx_active || s_ed_active || s_tx_turns.waiting) {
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
    mux_ed_cancel_own_locked(client);
    const bool on_channel = mux_on_channel_locked(client);
    const bool busy       = s_tx_active || s_ed_active;
    esp_err_t  err        = ESP_OK;

    if (client == ESP_IEEE802154_MUX_ZB) {
        if (!on_channel) {
            /* Off-channel Zigbee ED while locked (not in survey mode): report
             * INT8_MIN (ED_NO_READING) so survey_ed_cb never stores a fake dBm. */
            mux_answer_ed_locked(client, INT8_MIN);
        } else if (busy) {
            /* Never fake a survey reading when OpenThread is briefly mid-TX: tell
             * radio_ed.c the radio is busy, and it asks again at its next tick. */
            err = ESP_ERR_INVALID_STATE;
        } else {
            err = mux_ed_start_locked(client, duration);
        }
    } else if (busy || !on_channel || s_survey_active) {
        /* Never let OpenThread hijack a Zigbee channel survey or run an
         * off-channel hardware ED scan while locked. Virtualize so OT prefers
         * the locked channel. */
        const bool on_locked = s_locked_channel != 0 && s_client[client].channel == s_locked_channel;
        mux_answer_ed_locked(client, on_locked ? -90 : -10);
    } else {
        err = mux_ed_start_locked(client, duration);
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
    mux_shared_rx_t *shared = NULL;
    for (int i = 0; i < CONFIG_IEEE802154_RX_BUFFER_SIZE && !shared; i++) {
        if (s_shared_rx[i].frame == frame) {
            shared = &s_shared_rx[i];
        }
    }
    esp_err_t err = shared ? mux_release_shared_rx_locked(shared, client) : ieee802154_receive_handle_done(frame);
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

    for (int i = 0; i < MUX_CLIENT_N; i++) {
        if (!(target_mask & BIT(i))) {
            continue;
        }
        s_stats.rx_routed[i]++;
        if (s_client[i].cbs.rx_done_cb) {
            s_client[i].cbs.rx_done_cb(data, frame_info);
        } else {
            esp_ieee802154_mux_receive_handle_done((esp_ieee802154_mux_client_t)i, data);
        }
    }
}

void IRAM_ATTR ieee802154_mux_isr_receive_sfd_done(void)
{
    for (int i = 0; i < MUX_CLIENT_N; i++) {
        if (s_client[i].enabled && s_client[i].cbs.rx_sfd_done_cb) {
            s_client[i].cbs.rx_sfd_done_cb();
        }
    }
}

void IRAM_ATTR ieee802154_mux_isr_transmit_done(const uint8_t *frame, const uint8_t *ack,
                                                esp_ieee802154_frame_info_t *ack_frame_info)
{
    const esp_ieee802154_mux_client_t owner = s_tx_owner;
    const bool ours = s_tx_active;
    s_tx_active = false;

    if (ours) {
        s_stats.tx_ok[owner]++;
    }
    if (ours && s_client[owner].cbs.tx_done_cb) {
        s_client[owner].cbs.tx_done_cb(frame, ack, ack_frame_info);
    } else if (ack) {
        ieee802154_receive_handle_done(ack);
    }
    mux_radio_freed();
}

void IRAM_ATTR ieee802154_mux_isr_transmit_failed(const uint8_t *frame, esp_ieee802154_tx_error_t error)
{
    if (!s_tx_active) {
        return;
    }
    s_tx_active = false;
    mux_dispatch_tx_failed(s_tx_owner, frame, error);
    mux_radio_freed();
}

void IRAM_ATTR ieee802154_mux_isr_transmit_sfd_done(uint8_t *frame)
{
    esp_ieee802154_mux_client_t owner;

    if (ieee802154_get_state() == IEEE802154_STATE_TX_ENH_ACK ||
        (s_last_enhack_buf != NULL && frame == s_last_enhack_buf)) {
        /* Enh-ACK SFD belongs to OpenThread (note: ot_radio_transmit_sfd_done
         * asserts frame == &s_transmit_psdu || frame == s_enhack, so NEVER pass
         * Zigbee TX or normal auto-ACK SFDs to OpenThread!). */
        owner = ESP_IEEE802154_MUX_OT;
    } else if (s_tx_active) {
        owner = s_tx_owner;
    } else if (s_client[ESP_IEEE802154_MUX_ZB].enabled) {
        /* Normal HW auto-ACK SFD (ZB-81); only notify ZB if enabled. */
        owner = ESP_IEEE802154_MUX_ZB;
    } else {
        return;
    }
    if (s_client[owner].cbs.tx_sfd_done_cb) {
        s_client[owner].cbs.tx_sfd_done_cb(frame);
    }
}

void IRAM_ATTR ieee802154_mux_isr_energy_detect_done(int8_t power)
{
    if (!s_ed_active) {
        return;
    }
    mux_ed_ended();
    mux_dispatch_ed_done(s_ed_owner, power);
}

void IRAM_ATTR ieee802154_mux_isr_ed_failed(uint16_t error)
{
    (void)error;
    if (!s_ed_active) {
        return;
    }
    mux_ed_ended();

    /* Zigbee's radio_ed.c watch handles Zigbee ED retries; OpenThread expects
     * an energy-scan-done callback to unblock its scan state machine. */
    if (s_ed_owner == ESP_IEEE802154_MUX_OT) {
        mux_dispatch_ed_done(ESP_IEEE802154_MUX_OT, -90);
    }
}

esp_err_t IRAM_ATTR ieee802154_mux_isr_enh_ack_generator(uint8_t *frame,
                                                         esp_ieee802154_frame_info_t *frame_info,
                                                         uint8_t *enhack_frame)
{
    /* Only IEEE 802.15.4-2015 frames (Thread 1.2+) require SW Enh-ACK.
     * Route to OpenThread if enabled and frame belongs to OT (or broadcast). */
    if (!s_client[ESP_IEEE802154_MUX_OT].enabled ||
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
