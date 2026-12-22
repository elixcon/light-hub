#include "node_buttons.h"

#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "soc/soc_caps.h"

#include "auth.h"
#include "btn_gesture.h"
#include "button_db.h"
#include "light_math.h"
#include "local_lights.h"
#include "node_fallback.h"
#include "node_main.h"
#include "node_proto.h"
#include "node_zb.h"
#include "state_rev.h"

static const char *TAG = "node_btn";

/* What the sampler needs. Copied under a spinlock, since it runs on the esp_timer task
 * and must not take a mutex. */
typedef struct {
    bool             used;
    uint16_t         id;
    int8_t           gpio;
    uint8_t          key;
    bool             inverted;
    bool             is_switch;
    uint16_t         fallback;   /* a light to toggle when the hub cannot be reached; 0 none */
    zbc_btn_fsm_t    fsm;
    zbc_unlock_fsm_t unlock;
} slot_t;

typedef struct {
    uint8_t type;       /* MSG_* */
    uint8_t key;
    uint8_t event;
} msg_t;

enum { MSG_GESTURE, MSG_RESULT, MSG_UNLOCK_OPEN, MSG_UNLOCK_HOTSPOT };

/* What the stack said of each frame, until buttons_task has read it. Beside the queue,
 * not in it: a queue full of gestures would lose a "delivered", and the press would be
 * acted on here as well as at the hub. */
#define VERDICTS 16
static struct {
    uint8_t seq;
    bool    used;
    bool    delivered;
} s_verdicts[VERDICTS];

static slot_t             s_slots[NODE_MAX_KEYS];
static portMUX_TYPE       s_mux = portMUX_INITIALIZER_UNLOCKED;
static QueueHandle_t      s_queue;
static esp_timer_handle_t s_timer;
#if CONFIG_ZBC_UNLOCK_GPIO >= 0
static zbc_unlock_fsm_t   s_unlock_pin;
static bool               s_unlock_self;
#endif

static node_fb_t          s_fb;

static uint8_t gesture_event(zbc_btn_emit_t emit, bool is_switch)
{
    switch (emit) {
    case ZBC_EMIT_SHORT:        return is_switch ? NODE_BTN_SINGLE : NODE_BTN_CLICK;
    case ZBC_EMIT_DOUBLE:       return NODE_BTN_SECOND;
    case ZBC_EMIT_LONG:         return NODE_BTN_HOLD;
    case ZBC_EMIT_LONG_RELEASE: return NODE_BTN_RELEASE;
    /* LONG_REPEAT: the hub repeats a hold on its own clock until the release. */
    default:                    return 0;
    }
}

static void note_unlock(zbc_unlock_t u)
{
    if (u != UNLOCK_NONE) {
        const msg_t m = { .type = u == UNLOCK_OPEN ? MSG_UNLOCK_OPEN : MSG_UNLOCK_HOTSPOT };
        xQueueSend(s_queue, &m, 0);
    }
}

/* The esp_timer task: no locks but the spinlock, no blocking, nothing that takes the
 * stack lock. It decides that something happened and posts it. */
static void sample_cb(void *arg)
{
    (void)arg;
    const int64_t now = esp_timer_get_time();
    for (int i = 0; i < NODE_MAX_KEYS; i++) {
        portENTER_CRITICAL(&s_mux);
        const bool   used = s_slots[i].used;
        const int8_t pin  = s_slots[i].gpio;
        portEXIT_CRITICAL(&s_mux);
        if (!used) {
            break;   /* node_buttons_reload packs them */
        }
        if (pin < 0) {
            continue;
        }
        const int level = gpio_get_level(pin);

        zbc_btn_emit_t emit = ZBC_EMIT_NONE;
        zbc_unlock_t   u    = UNLOCK_NONE;
        bool           edge = false, is_sw = false;
        uint8_t        key  = 0;
        portENTER_CRITICAL(&s_mux);
        if (s_slots[i].used && s_slots[i].gpio == pin) {
            slot_t       *s   = &s_slots[i];
            const uint8_t was = s->fsm.stable;
            is_sw = s->is_switch;
            key   = s->key;
            /* No double-press wait: a click goes at once, since only the hub knows
             * whether this key has a use for a double, and a press close behind it
             * says so. */
            emit = is_sw ? btn_switch_step(&s->fsm, level, s->inverted, now)
                         : btn_step_eager(&s->fsm, level, s->inverted, now);
            u    = unlock_level(&s->unlock, level, s->inverted, now);
            edge = s->fsm.stable != was;
        }
        portEXIT_CRITICAL(&s_mux);
        if (edge) {
            node_state_page_changed();
        }
        note_unlock(u);
        const uint8_t ev = gesture_event(emit, is_sw);
        if (ev) {
            const msg_t m = { .type = MSG_GESTURE, .key = key, .event = ev };
            xQueueSend(s_queue, &m, 0);
        }
    }
#if CONFIG_ZBC_UNLOCK_GPIO >= 0
    if (s_unlock_self) {
        note_unlock(unlock_level(&s_unlock_pin, gpio_get_level(CONFIG_ZBC_UNLOCK_GPIO), true, now));
    }
#endif
}

static uint16_t fallback_of(uint8_t key)
{
    for (int i = 0; i < NODE_MAX_KEYS; i++) {
        if (s_slots[i].used && s_slots[i].key == key) {
            return s_slots[i].fallback;
        }
    }
    return 0;
}

static void run_local(uint8_t key)
{
    const uint16_t light = fallback_of(key);
    if (light) {
        const esp_err_t err = local_light_set(light, ZB_ONOFF_TOGGLE);
        ESP_LOGI(TAG, "Key %u: hub out of reach, toggled light %u (%s)", key, light, esp_err_to_name(err));
    }
}

static bool take_verdict(uint8_t *seq, bool *delivered)
{
    bool got = false;
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < VERDICTS && !got; i++) {
        if (s_verdicts[i].used) {
            got                = true;
            *seq               = s_verdicts[i].seq;
            *delivered         = s_verdicts[i].delivered;
            s_verdicts[i].used = false;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    return got;
}

static void buttons_task(void *arg)
{
    (void)arg;
    for (;;) {
        msg_t m;
        /* The timeout only runs the backstop: a verdict the stack never gives. */
        const TickType_t wait = node_fb_waiting(&s_fb) ? pdMS_TO_TICKS(1000) : portMAX_DELAY;
        const bool got = xQueueReceive(s_queue, &m, wait) == pdTRUE;
        const int64_t now = esp_timer_get_time();
        uint8_t key = 0, seq = 0;
        bool    delivered = false;
        while (take_verdict(&seq, &delivered)) {
            if (node_fb_result(&s_fb, seq, delivered, &key)) {
                run_local(key);
            }
        }
        while (node_fb_tick(&s_fb, now, &key)) {
            run_local(key);
        }
        if (!got) {
            continue;
        }
        switch (m.type) {
        case MSG_GESTURE: {
            const node_fb_press_t p = node_fb_press(&s_fb, m.key, m.event, fallback_of(m.key) != 0, now);
            if (p.act_now) {
                run_local(m.key);
            }
            if (node_zb_send_button(m.key, p.send_ev, p.seq) != ESP_OK && node_fb_result(&s_fb, p.seq, false, &key)) {
                /* Could not even be queued: nowhere to send it, so that was the verdict. */
                run_local(key);
            }
            break;
        }
        case MSG_RESULT:
            break;   /* only wakes the task: see s_verdicts */
        case MSG_UNLOCK_OPEN:
            auth_failsafe_open();
            zbc_state_bump();
            ESP_LOGW(TAG, "Failsafe opened by five presses");
            break;
        case MSG_UNLOCK_HOTSPOT:
            ESP_LOGW(TAG, "Ten presses: restarting into the setup hotspot");
            /* The last the hub hears until the hotspot closes. */
            node_zb_send_wifi_state(NODE_WIFI_HOTSPOT, NULL);
            vTaskDelay(pdMS_TO_TICKS(300));
            node_restart_into(NODE_ASK_HOTSPOT, 0);
            break;
        default:
            break;
        }
    }
}

void node_buttons_delivered(uint8_t seq, bool delivered)
{
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < VERDICTS; i++) {
        if (!s_verdicts[i].used) {
            s_verdicts[i].seq       = seq;
            s_verdicts[i].delivered = delivered;
            s_verdicts[i].used      = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    if (s_queue) {
        /* With no room for it the task has gestures to wake for. */
        const msg_t m = { .type = MSG_RESULT };
        xQueueSend(s_queue, &m, 0);
    }
}

bool node_buttons_hub_down(void)
{
    return s_fb.hub_down;
}

bool node_buttons_pin_state(uint16_t id, bool *pressed, int *level)
{
    bool found = false;
    int8_t pin = -1;
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < NODE_MAX_KEYS && !found; i++) {
        if (s_slots[i].used && s_slots[i].id == id) {
            found = true;
            pin   = s_slots[i].gpio;
            if (pressed) {
                *pressed = s_slots[i].fsm.stable != 0;
            }
        }
    }
    portEXIT_CRITICAL(&s_mux);
    if (found && pin >= 0 && level) {
        *level = gpio_get_level(pin);
    }
    return found && pin >= 0;
}

uint16_t node_buttons_fallback(const zbc_button_t *b)
{
    int n = 0;
    const zbc_btn_rule_t *r = button_db_rules((zbc_button_t *)b, ZBC_EV_SHORT, &n);
    for (int i = 0; i < n; i++) {
        if (r[i].action == ZBC_ACT_TOGGLE && r[i].ep != 0) {
            const uint16_t id = zbc_light_id_from_ieee(r[i].ieee);
            if (id) {
                return id;
            }
        }
    }
    return 0;
}

void node_buttons_reload(void)
{
    uint64_t wanted = 0;
    uint16_t ids[CONFIG_ZBC_MAX_BUTTONS];
    const int n = (int)button_db_list_ids(ids, CONFIG_ZBC_MAX_BUTTONS);
    /* One record at a time, on the heap: it carries room for every rule. */
    zbc_button_t *b = malloc(sizeof(*b));
    if (!b) {
        ESP_LOGE(TAG, "No memory to reload the buttons; keeping the ones already loaded");
        return;
    }
    slot_t next[NODE_MAX_KEYS] = { 0 };
    int used = 0;
    for (int i = 0; i < n && used < NODE_MAX_KEYS; i++) {
        if (button_db_get(ids[i], b) && b->src == ZBC_BTN_SRC_GPIO) {
            slot_t *s = &next[used++];
            s->used      = true;
            s->id        = b->id;
            s->gpio      = b->gpio;
            /* The hub's rules name a key, so it must not move when another button is
             * deleted: its id's, which button_db_wired_only keeps within the keys. */
            s->key       = (uint8_t)(b->id - 1);
            s->inverted  = b->inverted;
            s->is_switch = b->input == ZBC_INPUT_SWITCH;
            s->fallback  = node_buttons_fallback(b);
            if (!btn_pin_take(&wanted, b->gpio, b->pull)) {
                s->gpio = -1;
            }
        }
    }
    free(b);
    const bool unlock_self = btn_pins_settle(wanted);

    /* A button whose wiring did not change keeps its state, or a switch left on would
     * read as a flip every time the editor saves. */
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < NODE_MAX_KEYS; i++) {
        for (int j = 0; j < NODE_MAX_KEYS; j++) {
            if (next[i].used && s_slots[j].used && s_slots[j].id == next[i].id &&
                s_slots[j].gpio == next[i].gpio && s_slots[j].inverted == next[i].inverted &&
                s_slots[j].is_switch == next[i].is_switch) {
                next[i].fsm    = s_slots[j].fsm;
                next[i].unlock = s_slots[j].unlock;
            }
        }
    }
    memcpy(s_slots, next, sizeof(s_slots));
    portEXIT_CRITICAL(&s_mux);

#if CONFIG_ZBC_UNLOCK_GPIO >= 0
    s_unlock_self = unlock_self;
#else
    (void)unlock_self;
#endif
}

esp_err_t node_buttons_start(void)
{
    s_queue = xQueueCreate(8, sizeof(msg_t));
    if (!s_queue) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(buttons_task, "buttons", 4096, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    node_buttons_reload();
    const esp_timer_create_args_t args = { .callback = sample_cb, .name = "btn_poll" };
    ESP_RETURN_ON_ERROR(esp_timer_create(&args, &s_timer), TAG, "timer");
    ESP_RETURN_ON_ERROR(esp_timer_start_periodic(s_timer, BTN_POLL_US), TAG, "start");
    return ESP_OK;
}
