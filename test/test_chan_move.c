/* The end of a channel move (channel_work, main/zb_coordinator.c), second by
 * second: when Zigbee has changed, when it never does, and when OpenThread does
 * not take what it is told. The radio follows both networks, so a move that ends
 * with Thread on another channel leaves one of them deaf. */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int esp_err_t;
#define ESP_OK                0
#define ESP_FAIL              (-1)
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_TIMEOUT       0x107
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
#define portMAX_DELAY 0

static const char *TAG = "test";

typedef enum { ZB_MOVE_NONE = 0, ZB_MOVE_ANNOUNCED, ZB_MOVE_MOVING, ZB_MOVE_MOVED, ZB_MOVE_FAILED } zb_move_state_t;
typedef struct { zb_move_state_t state; uint8_t from, to; bool boot; int64_t at_us; } zb_channel_move_t;

#define ZBC_CHANNEL_SELF_WAIT_US  (15 * 1000000LL)
#define ZBC_CHANNEL_CHECK_US      (1 * 1000000LL)
#define ZBC_CHANNEL_SELF_TRIES    2

static zb_channel_move_t s_move;
static uint8_t  s_move_update_id, s_move_tries, s_thread_to, s_thread_tries;
static int64_t  s_move_asked_us;
static bool     s_move_given_up, s_collide_said;
static int      s_channel_timer = 1, s_refresh_timer = 2;
static struct { uint8_t channel; uint16_t pan_id; } s_net;

/* The world outside: the clock, Zigbee's channel, and an OpenThread that answers
 * `ot_answer` for the first `ot_busy` times it is told something. */
static int64_t   now_us;
static uint8_t   zb_channel, ot_channel, followed;
static int       ot_busy, ot_told, own_requests;
static esp_err_t ot_answer;
static bool      armed;

static int64_t esp_timer_get_time(void) { return now_us; }
static void esp_timer_stop(int t) { if (t == s_channel_timer) armed = false; }
static void esp_timer_start_once(int t, int64_t us) { (void)us; if (t == s_channel_timer) armed = true; }
static void esp_zigbee_lock_acquire(int t) { (void)t; }
static void esp_zigbee_lock_release(void) { }
static uint8_t ezb_nwk_get_current_channel(void) { return zb_channel; }
static void reach_forget_all(void) { }
static void zb_get_channel_move(zb_channel_move_t *out) { *out = s_move; }
static void move_set(zb_move_state_t state, uint8_t from, uint8_t to, bool boot)
{
    s_move = (zb_channel_move_t){ .state = state, .from = from, .to = to, .boot = boot };
}
static int send_channel_change_locked(uint16_t dst, uint8_t ch, uint8_t id)
{
    (void)dst; (void)ch; (void)id;
    own_requests++;
    return 0;
}
static void thread_mgr_follow(uint8_t ch, uint16_t pan) { (void)pan; followed = ch; }
static esp_err_t thread_mgr_migrate_channel(uint8_t ch, uint32_t delay_ms)
{
    (void)delay_ms;
    ot_told++;
    if (ot_busy != 0) {
        ot_busy -= ot_busy > 0;
        return ot_answer;
    }
    ot_channel = ch;
    return ESP_OK;
}

static void thread_tell(uint8_t channel, uint32_t delay_ms);
#include "chan-move.inc"

static int checks, failures;

static void check(bool ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        printf("\n  FAIL %s", what);
    }
}

/* A move from 20 to 25 as zb_move_channel leaves it. */
static void begin(int busy, esp_err_t answer)
{
    now_us     = 100 * 1000000LL;
    zb_channel = ot_channel = 20;
    followed   = 0;
    ot_told    = own_requests = 0;
    ot_busy    = busy;
    ot_answer  = answer;
    s_thread_to = s_thread_tries = 0;
    s_net.channel   = 20;
    s_move_given_up = false;
    s_move_tries    = 1;
    s_move_asked_us = now_us;
    thread_tell(25, 8500);
    move_set(ZB_MOVE_ANNOUNCED, 20, 25, false);
    armed = true;
}

/* Runs the timer until the move is over or `limit_s` have passed; Zigbee changes
 * after `zb_after_s`, or never when that is negative. Returns the seconds. */
static int run(int zb_after_s, int limit_s)
{
    int s = 0;
    while (armed && s < limit_s) {
        s++;
        now_us += 1000000;
        if (zb_after_s >= 0 && s >= zb_after_s) {
            zb_channel = 25;
        }
        armed = false;
        channel_work();
    }
    return s;
}

int main(void)
{
    /* As it should be. */
    begin(0, ESP_OK);
    int s = run(9, 100);
    check(s == 9 && s_move.state == ZB_MOVE_MOVED && ot_channel == 25 && followed == 25 && s_net.channel == 25,
          "a move that goes through");
    check(ot_told == 1, "Thread is told once");

    /* Busy for a while, still before Zigbee changes, and until after it has. */
    begin(4, ESP_ERR_TIMEOUT);
    s = run(9, 100);
    check(s == 9 && s_move.state == ZB_MOVE_MOVED && ot_channel == 25, "Thread busy at first");
    begin(13, ESP_ERR_TIMEOUT);
    s = run(9, 100);
    check(s == 13 && s_move.state == ZB_MOVE_MOVED && ot_channel == 25, "the move waits for a busy Thread");

    /* A request that failed is no more heard than one that never got through. */
    begin(3, ESP_FAIL);
    run(9, 100);
    check(s_move.state == ZB_MOVE_MOVED && ot_channel == 25, "Thread refused at first");

    /* No Thread: nothing to say again. */
    begin(-1, ESP_ERR_INVALID_STATE);
    s = run(9, 100);
    check(s == 9 && s_move.state == ZB_MOVE_MOVED && ot_told == 1, "Thread is not running");
    begin(-1, ESP_ERR_NOT_SUPPORTED);
    run(9, 100);
    check(s_move.state == ZB_MOVE_MOVED && ot_told == 1, "a build without Thread");

    /* Zigbee never changes: Thread went ahead and is brought back. */
    begin(0, ESP_OK);
    run(-1, 200);
    check(s_move.state == ZB_MOVE_FAILED && own_requests == 1, "given up after asking twice");
    check(ot_channel == 20 && followed == 20 && s_net.channel == 20, "Thread is brought back");

    /* The same with Thread busy just then, which left it on the new channel. */
    begin(0, ESP_OK);
    run(-1, 29);
    check(ot_channel == 25 && s_move.state == ZB_MOVE_MOVING, "Thread is ahead while Zigbee is asked again");
    ot_busy   = 5;
    ot_answer = ESP_ERR_TIMEOUT;
    run(-1, 200);
    check(s_move.state == ZB_MOVE_FAILED && ot_channel == 20 && followed == 20,
          "Thread is brought back although it was busy");
    check(own_requests == 1, "Zigbee is not asked again meanwhile");

    /* Zigbee changes after all, while Thread is being brought back. */
    begin(0, ESP_OK);
    run(-1, 29);
    ot_busy   = 5;
    ot_answer = ESP_FAIL;
    run(-1, 3);
    run(0, 200);
    check(s_move.state == ZB_MOVE_MOVED && ot_channel == 25 && followed == 25, "Zigbee changes at the last moment");

    /* A Thread that never takes it must not keep the move open for good. */
    begin(-1, ESP_FAIL);
    s = run(9, 1000);
    check(s_move.state == ZB_MOVE_MOVED && s < 100, "a Thread that never answers, moved");
    begin(-1, ESP_ERR_TIMEOUT);
    s = run(-1, 1000);
    check(s_move.state == ZB_MOVE_FAILED && s < 200 && !armed, "a Thread that never answers, given up");

    /* The next move starts its count again. */
    begin(3, ESP_ERR_TIMEOUT);
    check(s_thread_tries == 1 && s_thread_to == 25, "a new move counts from the start");

    if (failures) {
        printf("\n%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
