/* See radio_coex.h.
 *
 * The callback counters are single 32-bit words written only by the radio ISR,
 * each write atomic on this core, and read without a lock, as in radio_ed.c.
 * The hardware totals are folded from two tasks (the timer's and a status
 * request's), so they take a spinlock - held for a few register accesses. */
#include "radio_coex.h"
#include "radio_ed.h"

#include "esp_attr.h"
#include "esp_ieee802154.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "hal/ieee802154_ll.h"
/* The driver's own, from its private include directory (main/CMakeLists.txt):
 * the phase names and the prototype __wrap_ieee802154_set_txrx_pti must match. */
#include "esp_ieee802154_dev.h"
#include "esp_ieee802154_util.h"

#if CONFIG_IEEE802154_TXRX_STATISTIC
#error "CONFIG_IEEE802154_TXRX_STATISTIC clears the counters radio_coex.c reads"
#endif

static const char *TAG = "radio_coex";

/* The counters are 16 bits and stop at 0xFFFF rather than going round: both
 * boards read rx_coex 65533 hours after boot, the top less what stood in the
 * register at start. So each fold takes what has been counted and clears it,
 * as the driver's own statistics do (esp_ieee802154_debug.c). Listening broken
 * off by Wi-Fi comes with each of its wake-ups, ~10 a second; five seconds is a
 * thousandfold margin from the top. */
#define FOLD_US 5000000

enum { HW_RX, HW_RX_ACK, HW_TX_ACK, HW_COUNT };

static portMUX_TYPE        s_mux = portMUX_INITIALIZER_UNLOCKED;
static bool                s_on;
static uint32_t            s_total[HW_COUNT];
static esp_timer_handle_t  s_timer;

static volatile uint32_t s_tx_done;
static volatile uint32_t s_tx_no_ack;
static volatile uint32_t s_tx_bad_ack;
static volatile uint32_t s_tx_coex;
static volatile uint32_t s_tx_cca_busy;
static volatile uint32_t s_tx_other;
static volatile uint32_t s_rx;

/* >>> host-test region: acks <<< */
/* When each short address last acknowledged a frame of ours itself, for
 * radio_coex_acked_ago_us. The one longest ago gives way to a new one. */
#define ACK_ROWS 32
typedef struct {
    uint32_t at;           /* esp_timer time in units of 1.024 ms, never 0 */
    uint16_t addr;
} ack_row_t;

static IRAM_ATTR void acks_note(ack_row_t rows[ACK_ROWS], const uint8_t *frame, int64_t now_us)
{
    /* Ack requested, and a short destination: length, frame control (2),
     * sequence, PAN (2), destination (2). */
    if (frame[0] < 9 || !(frame[1] & 0x20) || ((frame[2] >> 2) & 3) != 2) {
        return;
    }
    const uint16_t addr = (uint16_t)(frame[6] | frame[7] << 8);
    const uint32_t now  = (uint32_t)(now_us >> 10) | 1u;
    int            row  = 0;
    for (int i = 0; i < ACK_ROWS; i++) {
        if (rows[i].at && rows[i].addr == addr) {
            row = i;
            break;
        }
        if (!rows[i].at || (rows[row].at && now - rows[i].at > now - rows[row].at)) {
            row = i;
        }
    }
    rows[row].addr = addr;
    rows[row].at   = now;
}

/* -1 when it never has, as far as the table knows. */
static int64_t acks_ago_us(const ack_row_t rows[ACK_ROWS], uint16_t addr, int64_t now_us)
{
    for (int i = 0; i < ACK_ROWS; i++) {
        if (rows[i].at && rows[i].addr == addr) {
            const uint32_t gone = ((uint32_t)(now_us >> 10) | 1u) - rows[i].at;
            return (int64_t)gone << 10;
        }
    }
    return -1;
}
/* >>> end host-test region: acks <<< */

/* Written by the radio ISR, under s_mux. */
static ack_row_t s_acks[ACK_ROWS];

/* >>> host-test region: listen-window <<< */
/* The listening window after a send - see radio_coex.h. 25 ms holds a device's
 * four tries, about 20 ms. Windows may take a fifth of the time, with half a
 * second saved up for a burst: a room's worth of commands. A window that
 * overlaps the last one is charged only for what it adds. */
#define LISTEN_WINDOW_US  25000U
#define LISTEN_SHARE      5U          /* one part in this many */
#define LISTEN_CREDIT_US  500000U

typedef struct {
    int64_t  until_us;    /* the window's end; 0 or past while none is open */
    int64_t  at_us;       /* when the credit was last worked out */
    uint32_t credit_us;
} listen_t;

/* False when the share is used up: a window already open keeps its end. */
static IRAM_ATTR bool listen_open(listen_t *w, int64_t now)
{
    const int64_t gone = now - w->at_us;
    /* 32-bit from here on, for the radio ISR's sake. */
    const uint32_t earned = gone >= (int64_t)LISTEN_CREDIT_US * LISTEN_SHARE
                                ? LISTEN_CREDIT_US : (uint32_t)gone / LISTEN_SHARE;
    w->at_us     = now;
    w->credit_us = w->credit_us + earned > LISTEN_CREDIT_US ? LISTEN_CREDIT_US : w->credit_us + earned;

    const uint32_t open = w->until_us > now ? (uint32_t)(w->until_us - now) : 0;
    const uint32_t cost = LISTEN_WINDOW_US > open ? LISTEN_WINDOW_US - open : 0;
    if (cost > w->credit_us) {
        return false;
    }
    w->credit_us -= cost;
    w->until_us   = now + LISTEN_WINDOW_US;
    return true;
}
/* >>> end host-test region: listen-window <<< */

/* Written by the radio ISR and the esp_timer task, under s_mux. */
static listen_t            s_listen;
static bool                s_listen_armed;
static esp_timer_handle_t  s_listen_timer;
static volatile uint32_t   s_listen_opened;
static volatile uint32_t   s_listen_capped;

/* Each counter is cleared right after it is read, so a count that lands in
 * between is lost - a window of two register accesses. The driver clears one
 * bit at a time and nothing says whether a bit left set holds its counter at
 * zero, so the register is left at 0. */
static void take_hw(uint32_t out[HW_COUNT])
{
    out[HW_RX] = ieee802154_ll_get_rx_abort_coex_cnt() & 0xFFFFU;
    ieee802154_ll_clear_debug_cnt(IEEE802154_RX_ABORT_COEX_CNT_CLEAR);
    out[HW_RX_ACK] = ieee802154_ll_get_rx_ack_abort_coex_cnt() & 0xFFFFU;
    ieee802154_ll_clear_debug_cnt(IEEE802154_RX_ACK_ABORT_COEX_CNT_CLEAR);
    out[HW_TX_ACK] = ieee802154_ll_get_tx_ack_abort_coex_cnt() & 0xFFFFU;
    ieee802154_ll_clear_debug_cnt(IEEE802154_TX_ACK_ABORT_COEX_CNT_CLEAR);
    ieee802154_ll_clear_debug_cnt(0);
}

static void fold_locked(void)
{
    if (!s_on) {
        return;
    }
    uint32_t now[HW_COUNT];
    take_hw(now);
    for (int i = 0; i < HW_COUNT; i++) {
        s_total[i] += now[i];
    }
}

/* esp_timer task: a spinlock and a few register accesses, nothing blocking. */
static void fold_cb(void *arg)
{
    (void)arg;
    portENTER_CRITICAL(&s_mux);
    fold_locked();
    portEXIT_CRITICAL(&s_mux);
}

void __wrap_ieee802154_set_txrx_pti(ieee802154_txrx_scene_t txrx_scene);

/* esp_timer task: a spinlock and the priority, nothing blocking. The window has
 * been moved on when something was sent since. The driver is told only while it
 * listens: in any other phase it sets the listening priority itself once it is
 * back, and a send must not be put down to it. */
static void listen_end_cb(void *arg)
{
    (void)arg;
    portENTER_CRITICAL(&s_mux);
    const int64_t left = s_listen.until_us - esp_timer_get_time();
    if (left <= 0 || esp_timer_start_once(s_listen_timer, (uint64_t)left) != ESP_OK) {
        s_listen.until_us = 0;
        s_listen_armed    = false;
        if (s_on && ieee802154_get_state() == IEEE802154_STATE_RX) {
            __wrap_ieee802154_set_txrx_pti(IEEE802154_SCENE_RX);
        }
    }
    portEXIT_CRITICAL(&s_mux);
}

int64_t radio_coex_acked_ago_us(uint16_t short_addr)
{
    portENTER_CRITICAL(&s_mux);
    const int64_t ago = acks_ago_us(s_acks, short_addr, esp_timer_get_time());
    portEXIT_CRITICAL(&s_mux);
    return ago;
}

/* Radio ISR, a frame of ours sent and acknowledged. The driver goes back to
 * listening right after this, and __wrap_ieee802154_set_txrx_pti then finds the
 * window open. Without a timer to end it there is no window: a listening
 * priority left high cuts Wi-Fi off for good. */
static IRAM_ATTR void listen_after(const uint8_t *frame)
{
    /* Frame control, bit 5: an ack was asked for, so it went to one device.
     * Nobody answers a broadcast within milliseconds. */
    if (!s_listen_timer || !(frame[1] & 0x20)) {
        return;
    }
    portENTER_CRITICAL_ISR(&s_mux);
    if (!listen_open(&s_listen, esp_timer_get_time())) {
        s_listen_capped++;
    } else {
        s_listen_opened++;
        if (!s_listen_armed) {
            s_listen_armed = esp_timer_start_once(s_listen_timer, LISTEN_WINDOW_US) == ESP_OK;
            if (!s_listen_armed) {
                s_listen.until_us = 0;
            }
        }
    }
    portEXIT_CRITICAL_ISR(&s_mux);
}

void radio_coex_start(void)
{
    /* What the counters hold from before is not ours to count. */
    uint32_t stale[HW_COUNT];
    portENTER_CRITICAL(&s_mux);
    take_hw(stale);
    s_on = true;
    portEXIT_CRITICAL(&s_mux);

    if (!s_listen_timer) {
        const esp_timer_create_args_t args = { .callback = listen_end_cb, .name = "radio_listen" };
        if (esp_timer_create(&args, &s_listen_timer) != ESP_OK) {
            ESP_LOGE(TAG, "Could not create the listening window's timer");
            s_listen_timer = NULL;
        }
    }
    if (!s_timer) {
        const esp_timer_create_args_t args = { .callback = fold_cb, .name = "radio_coex" };
        if (esp_timer_create(&args, &s_timer) != ESP_OK) {
            ESP_LOGE(TAG, "Could not create the coexistence counter timer");
            return;
        }
    }
    if (esp_timer_start_periodic(s_timer, FOLD_US) != ESP_OK) {
        ESP_LOGE(TAG, "Could not start the coexistence counter timer");
    }
}

void radio_coex_stop(void)
{
    if (s_timer) {
        esp_timer_stop(s_timer);
    }
    portENTER_CRITICAL(&s_mux);
    fold_locked();
    s_on = false;
    portEXIT_CRITICAL(&s_mux);
}

void radio_coex_get_stats(radio_coex_stats_t *out)
{
    portENTER_CRITICAL(&s_mux);
    fold_locked();
    out->rx_coex     = s_total[HW_RX];
    out->rx_ack_coex = s_total[HW_RX_ACK];
    out->tx_ack_coex = s_total[HW_TX_ACK];
    portEXIT_CRITICAL(&s_mux);

    out->listen_opened = s_listen_opened;
    out->listen_capped = s_listen_capped;

    out->tx_done     = s_tx_done;
    out->tx_no_ack   = s_tx_no_ack;
    out->tx_bad_ack  = s_tx_bad_ack;
    out->tx_coex     = s_tx_coex;
    out->tx_cca_busy = s_tx_cca_busy;
    out->tx_other    = s_tx_other;
    out->rx          = s_rx;
}

void __real_esp_ieee802154_receive_done(uint8_t *frame, esp_ieee802154_frame_info_t *frame_info);
void __real_esp_ieee802154_transmit_done(const uint8_t *frame, const uint8_t *ack,
                                         esp_ieee802154_frame_info_t *ack_frame_info);
void __real_esp_ieee802154_transmit_failed(const uint8_t *frame, esp_ieee802154_tx_error_t error);

/* All three called by the driver from the radio ISR. */
IRAM_ATTR void __wrap_esp_ieee802154_receive_done(uint8_t *frame, esp_ieee802154_frame_info_t *frame_info)
{
    s_rx++;
    __real_esp_ieee802154_receive_done(frame, frame_info);
}

IRAM_ATTR void __wrap_esp_ieee802154_transmit_done(const uint8_t *frame, const uint8_t *ack,
                                                   esp_ieee802154_frame_info_t *ack_frame_info)
{
    s_tx_done++;
    portENTER_CRITICAL_ISR(&s_mux);
    acks_note(s_acks, frame, esp_timer_get_time());
    portEXIT_CRITICAL_ISR(&s_mux);
    listen_after(frame);
    __real_esp_ieee802154_transmit_done(frame, ack, ack_frame_info);
}

IRAM_ATTR void __wrap_esp_ieee802154_transmit_failed(const uint8_t *frame, esp_ieee802154_tx_error_t error)
{
    switch (error) {
    case ESP_IEEE802154_TX_ERR_NO_ACK:      s_tx_no_ack++;   break;
    case ESP_IEEE802154_TX_ERR_INVALID_ACK: s_tx_bad_ack++;  break;
    case ESP_IEEE802154_TX_ERR_COEXIST:     s_tx_coex++;     break;
    case ESP_IEEE802154_TX_ERR_CCA_BUSY:    s_tx_cca_busy++; break;
    default:                                s_tx_other++;    break;
    }
    __real_esp_ieee802154_transmit_failed(frame, error);
}

void __real_ieee802154_set_txrx_pti(ieee802154_txrx_scene_t txrx_scene);

/* >>> host-test region: radio-pti <<< */
/* The send priority - see radio_coex.h. Called by the driver whenever it
 * changes phase, from the radio ISR as often as not. The send phase is raised,
 * and listening while a window after a send is open; every other phase is the
 * driver's own, and the driver sets the listening phase again once a send has
 * finished. A timed send (IEEE802154_SCENE_TX_AT) is left alone: Zigbee makes
 * none.
 *
 * The acknowledgement of a frame taken in has a priority of its own, which the
 * driver sets once, to middle, when it starts. It goes up and down with the
 * window: a frame that came in only because listening bid high would otherwise
 * lose the antenna before it is acknowledged, and be sent again. */
IRAM_ATTR void __wrap_ieee802154_set_txrx_pti(ieee802154_txrx_scene_t txrx_scene)
{
    /* An energy scan sets the listening phase too, and at the listening level an
     * associated Wi-Fi refuses it every time - see radio_ed.h. A scan is the
     * stack's alone (forming, or a channel survey somebody asked for), and runs
     * 138 ms a channel; its listening is raised for that long and no longer. */
    if (txrx_scene == IEEE802154_SCENE_RX && radio_ed_live()) {
        esp_coex_ieee802154_txrx_pti_set(IEEE802154_HIGH);
        return;
    }
    if (txrx_scene == IEEE802154_SCENE_RX) {
        const bool window = s_listen.until_us > esp_timer_get_time();
        esp_coex_ieee802154_ack_pti_set(window ? IEEE802154_HIGH : IEEE802154_MIDDLE);
        if (window) {
            esp_coex_ieee802154_txrx_pti_set(IEEE802154_HIGH);
            return;
        }
    }
    if (txrx_scene == IEEE802154_SCENE_TX || txrx_scene == IEEE802154_SCENE_TX_AT) {
        esp_coex_ieee802154_txrx_pti_set(IEEE802154_MIDDLE);
        return;
    }
    __real_ieee802154_set_txrx_pti(txrx_scene);
}
/* >>> end host-test region: radio-pti <<< */
