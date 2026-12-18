/* Physical buttons: sampling the pins, telling one gesture from another, and
 * turning the winning rule into a lighting command.
 *
 * Sampling is a 10 ms poll rather than an interrupt. At that rate the reading is
 * debounced by construction, there is no ISR service to install, nothing has to
 * live in IRAM, and the 802.15.4 task is left entirely alone - which matters on
 * a chip where one radio is already being time-shared.
 *
 * The gesture machine (btn_step) is deliberately free of ESP-IDF: it takes a raw
 * level and a timestamp and returns an event, so it can be lifted into a file of
 * its own and compiled with cc to be driven over synthetic press trains. Timing
 * faults here show up on hardware only as "the switch feels wrong sometimes",
 * which is not a thing anyone can debug from a serial log. Same reasoning as
 * zbc_pchip and the multipart parser in ota.c.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "btn_gesture.h"
#include "button_db.h"
#include "remote.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Two different things.
 *
 * BTN_STEP_US is what the number in the editor means: "6 % steps" is 6 % every
 * 250 ms, so 24 % per second and a little over four seconds end to end.
 *
 * BTN_REPEAT_US is how often a command actually goes out, and is much longer: a
 * command every 250 ms saturates the link, the lamps' own reports come back out
 * of order, and a lamp can still be climbing seconds after the last command.
 *
 * It costs nothing in smoothness, because the transition sent with each command
 * is the gap to the next one, so the lamp interpolates continuously. What a long
 * interval does cost is how far the last command is still travelling when the
 * button comes up, which is what lighting_target_stop_ramp() is for. The sweep
 * speed is unchanged, because each command is worked out from how long the
 * button has been held, not by adding a step to the last one. */
#define BTN_STEP_US     (250 * 1000)

/* How long a hold runs before it is ended by the clock rather than by the
 * remote. A release is a single frame on a link that drops them, and without a
 * cap a lost one leaves a command a second going out for ever. Long enough that
 * nobody reaches it with a finger on a button. */
#define ZBTN_HOLD_MAX_US  (30 * 1000 * 1000)

/* How long a hold made of ZB_REMOTE_HOLD_TICKs survives without one: one and a
 * half times the gap the remote itself leaves between frames, within these
 * bounds, and ZBTN_TICK_QUIET_US until a gap has been measured.
 *
 * It has to be learned: one remote sends every 100 ms and another every second.
 * A fixed timeout shorter than the gap ends the hold between every
 * pair of frames: each frame starts a new sweep and each silence sends a
 * release, and on a turn down the light goes down and back up on every frame. */
#define ZBTN_TICK_QUIET_US      (800 * 1000)
#define ZBTN_TICK_QUIET_MIN_US  (350 * 1000)
#define ZBTN_TICK_QUIET_MAX_US  (1500 * 1000)

/* A tick hold also repeats at the remote's own pace, and its commands aim only
 * that far ahead, rather than BTN_REPEAT_US. A sweep command aims one interval
 * beyond where the sweep is, so a full second of look-ahead is a second the light
 * coasts on after the wheel stops, on top of the silence it takes to notice. Not
 * below this, so a fast remote costs at most two commands a second per lamp. */
#define ZBTN_TICK_REPEAT_MIN_US (500 * 1000)
/* A longer gap than this is a new turn, not the remote's cadence. */
#define ZBTN_TICK_GAP_MAX_US    (1500 * 1000)

/* A wheel that counts its notches (ZB_REMOTE_TURN) does not sweep: each command
 * moves the light by the notches since the last one, so it ends up where the wheel
 * was turned to, however fast.
 *
 * A BILRESA passes its notches on in bursts 0.1 to 0.5 s apart. So commands go out
 * at most this often, the first of a turn at once, and each takes ZBTN_TURN_FADE_DS,
 * longer than most gaps, so that the light is still moving when the next one comes.
 * Played back on recorded turns (the captures in github.com/Vituhlos/ha-ikea-bilresa)
 * the light stood still for 2-4 % of the turn, against 40-50 % as a sweep. */
#define ZBTN_TURN_GAP_US        (300 * 1000)
#define ZBTN_TURN_FADE_DS       6
/* The first notch after a pause this long is to be seen at once. */
#define ZBTN_TURN_IDLE_US       (1500 * 1000)
#define ZBTN_TURN_FIRST_DS      2
/* The wheel closes a multi-press and opens the next several times in one turn, so
 * what ends the turn is silence, longer than its longest gap. */
#define ZBTN_TURN_QUIET_US      (1200 * 1000)

/* How long a Stop waits before it ends a Move hold. An IKEA SYMFONISK (E1744)
 * turned steadily puts a Stop on air every 0.2-1.7 s and the next Move 21-67 ms
 * after it, so taking each Stop at its word would end and restart the sweep
 * several times a second. A Move inside this window carries the hold on. The
 * cost is a release that lands this much later - while the lamp is still
 * ramping anyway, and the release reckons from the moment it lands. */
#define ZBTN_STOP_GRACE_US      (150 * 1000)

/* The same three gestures, from a press that arrived over the mesh. Kept apart
 * from zbc_btn_fsm_t because almost none of that state applies: there is no raw
 * level, nothing to debounce, and no threshold to cross - the remote has already
 * decided. */
typedef struct {
    uint8_t pending_click;   /* a click waiting out the double-press window */
    uint8_t holding;
    uint8_t tick_hold;       /* the hold ends on silence, not on a release */
    uint8_t turning;         /* the hold, or the last one, is a wheel's turn: see zbtn_turn */
    uint8_t notches;         /* turned and not acted on yet */
    int64_t clicked_at;
    int64_t held_since;
    int64_t next_repeat;
    int64_t last_tick;
    int64_t tick_gap;        /* the remote's last measured gap between ticks, 0 until one is */
    int64_t stop_at;         /* a Stop is waiting out ZBTN_STOP_GRACE_US until then; 0 if not */
} zbc_zbtn_fsm_t;

/* Ends a hold now, whatever kind and whatever is pending. LONG_RELEASE if one
 * was running, NONE otherwise. */
zbc_btn_emit_t zbtn_end_now(zbc_zbtn_fsm_t *st);

/* One step for one Zigbee button. `ev` is ZB_REMOTE_NONE when this is the 10 ms
 * sampler calling, which is what produces the repeats during a hold and the
 * short press at the end of the double-press window. */
zbc_btn_emit_t zbtn_step(zbc_zbtn_fsm_t *st, zb_remote_ev_t ev, bool want_double,
                         int64_t now_us);

/* The same for a wheel that turned by `notches`. They add up in the machine until
 * zbtn_take_notches() collects them, which the one who acts on the LONG or the
 * LONG_REPEAT does. */
zbc_btn_emit_t zbtn_turn(zbc_zbtn_fsm_t *st, uint8_t notches, int64_t now_us);
int            zbtn_take_notches(zbc_zbtn_fsm_t *st);

/* A decoded press from a remote. Called from the Zigbee task, so it takes no
 * mutex and does not block: it steps the machine under the sampler's spinlock
 * and posts to the same queue a pin does. `key` may be ZB_REMOTE_KEY_ANY, which
 * a Stop uses to end whichever key of that endpoint is holding. `notches` is how
 * far a wheel turned, with ZB_REMOTE_TURN. */
void buttons_remote_event(const uint8_t ieee[8], uint8_t ep, uint8_t key, zb_remote_ev_t ev,
                          uint8_t notches);

/* An occupancy report from a motion sensor, delivered by zb_coordinator in the
 * Zigbee task (zb_sensor_cb_t). Same contract as buttons_remote_event. */
void buttons_sensor_event(const uint8_t ieee[8], uint8_t ep, bool occupied, bool reports_clear);

/* Milliseconds since this Zigbee button last heard from its remote, or this
 * sensor from its sensor, or -1 when it is neither or has heard nothing. The
 * GPIO equivalent is buttons_pin_state: both exist so the UI can tell
 * "mis-configured" from "nobody has touched it". */
int64_t buttons_last_event_ms(uint16_t id);

/* A sensor's state as its rules see it: `occupied` once motion has run its
 * rules and the no-motion ones are still to come, and the milliseconds until
 * those are due (-1 when none are). False when the button is not a sensor. */
bool buttons_sensor_state(uint16_t id, bool *occupied, int64_t *clear_in_ms);

/* The button's actions still waiting out their delays: how many, and the
 * milliseconds until the first. False when there are none. */
bool buttons_delayed(uint16_t id, int *count, int64_t *next_ms);

/* Drops the button's waiting actions: it was changed, and what it scheduled
 * belongs to rules that may no longer exist. */
void buttons_forget_delayed(uint16_t id);

/* A room or a device is being deleted: the rules that name it lose it
 * (button_db_forget_group / _device), and whatever they left waiting for it is
 * dropped. Call these, not button_db's: the id or address goes to the next
 * room or light made, and a waiting rule would act on that. */
void buttons_forget_group(uint16_t group_id);
void buttons_forget_device(const uint8_t ieee[8]);

/* Starts the sampler and the task that runs the actions. Safe to call before
 * Zigbee is up: the pins are read either way, so wiring can be checked from the
 * setup portal, but actions are skipped until the stack is running. */
esp_err_t buttons_start(void);

/* Re-reads button_db and reconfigures the pins. Called whenever the HTTP layer
 * changes a button, so a pin change takes effect without a reboot. */
void buttons_reload(void);

/* The live reading, for the UI - a wiring mistake is otherwise invisible.
 * `pressed` is the debounced logical state, `level` the raw pin. False when the
 * button has no pin yet. */
bool buttons_pin_state(uint16_t id, bool *pressed, int *level);

/* Runs a gesture as though it had been pressed, for the UI's Test button. A
 * sensor's ZBC_EV_MOTION or ZBC_EV_CLEAR runs that event's rules and leaves what
 * the sensor last reported alone.
 *
 * A long press is simulated by holding the pin down for `hold_ms` rather than by
 * posting the event, so the whole real path runs - debounce, the hold threshold,
 * the repeats and the release that stops the lamps. Firing a bare long press
 * would exercise none of that, which is the part worth testing. A short or a
 * double press has no repeats and no release, so those are posted directly.
 * hold_ms is ignored for anything but a long press, and 0 means a default. */
esp_err_t buttons_fire(uint16_t id, zbc_btn_event_t ev, int hold_ms);

#ifdef __cplusplus
}
#endif
